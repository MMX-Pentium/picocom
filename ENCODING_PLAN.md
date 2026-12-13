# picocom 文字エンコード切り替え対応計画書

## 1. 基本方針・スコープ

`luit` による外部プロセスラッピングや追加 PTY に依存せず、`picocom` 本体に軽量な双方向文字エンコード変換機能を内蔵する。接続中のリアルタイム切り替えに対応しつつ、`picocom` 本来の軽量性・シリアル制御互換性・既存 CLI 互換性を維持する。

| 項目 | 方針 |
| :--- | :--- |
| フォーク元 | `picocom-ng/picocom` (`main` ブランチベース) |
| ライセンス | GPL-2.0（フォーク元を継承） |
| 実装言語 | C |
| 変換エンジン | POSIX `iconv()` API（外部プロセス・追加ライブラリ不要） |
| デフォルト動作 | `raw`（従来どおり無変換） |
| 対象文字コード | OS の `iconv` が対応する ASCII 互換ステートレス文字コード（UTF-8, CP932, Shift_JIS, EUC-JP, ISO-8859-1, GBK, Big5, EUC-KR 等） |
| 対応 OS | Linux (glibc / musl) / macOS / FreeBSD |
| ビルド制御 | `FEATURE_ENCODING ?= 1`（`0` で完全除外可能） |

### 明示的な Non-goal（対象外）
1. **ステートフル文字コード（ISO-2022-JP 等）および UTF-16/32**: ESC シーケンスが端末制御と衝突する問題や NUL バイト頻出による端末互換性問題のため対象外。
2. **文字コード自動判定・独自変換テーブル**: `iconv` に委譲し、軽量性を保つ。
3. **`--local-encoding` / `--list-encodings` / `--encoding-errors`**: 過剰な複雑化を避けるため設けない（後述）。

---

## 2. アーキテクチャとローカル文字コード

* **RX・TX 独立コンテキスト**: `picocom` 内部に RX 用（接続先 → ローカル）と TX 用（ローカル → 接続先）の独立した `iconv_t` コンテキストを保持する。
* **ローカル側文字コードの決定**: `setlocale(LC_CTYPE, "")` と `nl_langinfo(CODESET)` で端末ロケールから自動取得する。取得できない場合や `"C"` / `"POSIX"` の場合は `"UTF-8"` にフォールバックする。
* **ポート制御の非干渉**: エンコード切り替え時にシリアルポートの再オープン、`term_apply()`、`term_flush()`、DTR/RTS 操作は一切行わない。

---

## 3. CLI・対話コマンド・設定ファイル仕様

### CLI オプション・設定ファイル
* `--encoding <name>`（ロングオプション追加、`raw` で無変換）
* `configfile.c`（`FEATURE_CONFIGFILE=1` 時）および `bash_completion/picocom`、`picocom.1.md` にも対応させる。
* **初期スコープの簡素化**: `--rx-encoding` / `--tx-encoding` の分離は初期版では設けず、`--encoding` で一括指定する（内部では RX/TX 独立コンテキストを保持するため、将来的な `RX:TX` 構文等への拡張は容易）。
* **競合チェック**: `--encoding` が有効（`raw` 以外）な状態で `--imap` に `8bithex` または `nrmhex` が指定された場合は、バイト列の意味が曖昧になるため起動時エラーとする。

### 接続中のキー操作（`picocom.c`）
既存のコマンド一覧に空きのある `C-e` (`KEY_ENCODING = CKEY('e')`) を割り当てる。

| キー操作 | 動作 |
| :--- | :--- |
| `C-a` `C-e` | 単一行プロンプト（`linenoise` 等既存入力機構）でエンコード名を入力し即時切り替え（空入力または `C-c` でキャンセル、`raw` で無変換へ戻す） |
| `C-a` `C-v` | `show_status()` に `*** encoding: <name> (local: <local>)` およびエラーカウントを表示 |
| `C-a` `C-h` / `C-a` `C-k` | `show_keys()` に `[C-e] : change encoding` を追加 |

---

## 4. `picocom.c` 実コード構造に基づく統合設計

現行の `picocom-ng` ソース構造に合わせて以下の経路に統合する。

### データ処理順序
* **RX（受信）**:
  `read(tty_fd)` → `--logfile`（生バイト記録） → `encoding_convert(&rx_ctx)` → `do_map(opts.imap)` → `writen_ni(STO)`
* **TX（送信）**:
  `read(STI)` → エスケープ判定 → `do_map(opts.omap)` / ローカルエコー `opts.emap` → `encoding_convert(&tx_ctx)` → `tty_q` へ追加 → `write(tty_fd)`
* **HEX 送信 (`KEY_HEX` / `C-a C-w`)**:
  既存仕様どおり `do_map(opts.omap)` と `opts.lecho`（`opts.emap`）は適用しつつ、**`encoding_convert(&tx_ctx)` のみをバイパス**する。そのため内部関数を以下のように分離する。
  * `tty_q_push_raw(const char *s, int len)`（`omap`/`lecho` のみ適用して `tty_q` へ積む。`raw` モードや `KEY_HEX` で使用）
  * `tty_q_push_text(const char *s, int len)`（`omap`/`lecho` 適用後、TX エンコードが有効なら変換して `tty_q_push_bytes()` 相当で `tty_q` へ積む。通常入力・`initstring` で使用）
* **X/Y/ZMODEM (`KEY_SEND` / `KEY_RECEIVE`)**:
  外部コマンドに `tty_fd` を直接渡す既存実装のため変更不要（無変換バイパス維持）。

### `loop()` の `select()` タイムアウトとバックプレッシャー
1. **`select()` タイムアウト共存**:
   現行 `loop()` は `opts.exit_after >= 0` 用に `ptv` を設定してアイドルタイムアウト `LE_IDLE` を判定している。RX/TX どちらかの `pending_len > 0` の場合は、`EINVAL` 滞留フラッシュ用タイムアウト（例: 100ms）と `opts.exit_after` の残り時間のうち**短い方**を `ptv` に設定し、`select()` が `0` を返した際に `pending` フラッシュ期限と `LE_IDLE` を厳密に区別する。
2. **`E2BIG` と `TTY_Q_SZ` バックプレッシャー**:
   変換後のバイト列は元のバイト列より長くなる場合がある（例: CP932 2バイト → UTF-8 3バイト）。TX 側変換では十分なサイズの一時スタックバッファ（例: `char enc_buf[STI_RD_SZ * 4]`）またはループ処理を用いて `E2BIG` を解消しながら `tty_q` へ積む。`TTY_Q_SZ > 0` で `tty_q` 上限に達した場合は未送信残量を保持するか、既存の `\x07` ビープ通知仕様に合わせる。

---

## 5. 変換モジュール設計（`encoding.h` / `encoding.c`）

### コンテキスト構造体
```c
#define ENC_PENDING_MAX 16
#define ENC_TIMEOUT_MS  100

typedef struct {
    iconv_t cd;
    bool enabled;
    bool input_is_utf8;          /* TX側等、入力がUTF-8かどうか */
    bool output_is_utf8;         /* RX側等、出力がUTF-8かどうか */
    char from[64];
    char to[64];
    uint8_t pending[ENC_PENDING_MAX];
    size_t pending_len;
    struct timespec pending_since;
    uint64_t error_count;
} encoding_ctx_t;
```

### エッジケース対策（レビュー反映事項）
1. **分割受信 (`EINVAL`) とタイムアウト排出**:
   `iconv()` が `EINVAL` を返した場合、未消費の末尾バイト列を `pending` に保持し `pending_since` を記録する。次回受信時に `pending` と新規入力を連結して再変換する。ノイズ等で後続バイトが `ENC_TIMEOUT_MS` (100ms) 以内に届かない場合は、`pending` 先頭1バイトを不正バイトとして置換文字へ変換し、残りを再試行する。
2. **不正バイト・変換不能文字 (`EILSEQ`) の置換固定**:
   エラーモード切り替え（`strict` / `skip`）は廃止し、**置換固定**とする。
   * **RX 側（ローカルが UTF-8）**: `U+FFFD`（`0xEF 0xBF 0xBD`）を出力し、入力をスキップして再開。
   * **TX 側（入力が UTF-8）**: 1バイト単位ではなく **UTF-8 コードポイント単位（1〜4バイト）で入力をスキップ**し、`?`（1バイト）を出力する。これにより4バイト絵文字等が `????` に化けるのを防ぐ。
   * **musl libc 互換性の注記**: musl の `iconv()` は変換不能文字で `EILSEQ` を返さず `*` に置換して成功（非ゼロの不可逆変換数）を返すため、musl 環境では `?` ではなく `*` が送信される仕様とする（エラーカウントは不可逆変換数の戻り値でも加算する）。
3. **`E2BIG`（出力バッファ不足）**:
   出力バッファが満杯になった場合は、そこまでの出力を消費側へ渡し、残入力で変換を継続する。
4. **NUL バイト (`0x00`)**:
   文字列関数（`strlen` 等）を使わず、すべて `size_t len` ベースで処理し、バイナリ/NUL を透過させる。
5. **動的切り替え手順（`C-a C-e`）**:
   1. 新エンコード名で一時的な `rx_new` / `tx_new` を `encoding_init()` で生成（失敗時は既存コンテキストを一切壊さずエラー表示して継続）。
   2. 旧 `rx` / `tx` の `pending` に未完成バイトが残っている場合は置換文字としてフラッシュ（または破棄）し、出力を出し切る。
   3. 旧コンテキストを `encoding_destroy()` で解放し、新コンテキストへ差し替える。

---

## 6. ビルド・テスト計画

### ビルド設定
* `Makefile`:
  * `FEATURE_ENCODING ?= 1` を追加。有効時は `-DUSE_ENCODING`、`SRCS += encoding.c`、`LDLIBS += $(ICONV_LIBS)` を追加。
  * `ICONV_LIBS ?=` を用意（Linux glibc では空でリンク可能、外部 libiconv 環境では `-liconv` を指定可能）。
  * `make FEATURE_ENCODING=0` でエンコード機能を完全に除外可能。
* `Makefile.bsd`:
  * `ICONV_LIBS ?= -liconv` をデフォルト設定。

### テスト計画（既存資産の活用）
* **単体テスト (`test_encoding.c`)**:
  * Raw 無変換動作、CP932 / Shift_JIS / EUC-JP 双方向変換
  * マルチバイト文字の 1バイト分割受信・送信
  * `EINVAL` タイムアウト強制排出
  * `EILSEQ`（RX `U+FFFD` 置換、TX UTF-8 多バイト単位スキップで `?` 1文字になること）
  * `E2BIG` 出力バッファ境界、NUL バイト通過、動的切り替え時のロールバック
* **結合・スモークテスト (`fakeserial.c` + `tests/smoke`)**:
  * `--encoding CP932` での PTY 双方向通信
  * `C-a C-e` による接続中エンコード切り替え
  * `C-a C-w`（HEX 送信）時の変換バイパス
  * `--logfile` への生バイト記録の無傷性確認
  * `FEATURE_SANITIZE=1`（ASan / UBSan）での検証

---

## 7. 開発ロードマップ（計 4〜6人日）

1. **Milestone 1: コア実装・統合 MVP（3〜4人日）**
   * `encoding.h` / `encoding.c` の実装と `test_encoding.c` 単体テスト
   * `picocom.h` / `picocom.c` 統合（`--encoding`、`C-a C-e`、`C-a C-v`、`C-a C-w` バイパス、`select()` タイムアウト共存）
   * `Makefile` / `Makefile.bsd` 対応、`fakeserial` を用いたスモークテスト
2. **Milestone 2: 周辺整備・検証（1〜2人日）**
   * `configfile.c` / `test_configfile.c` / `test_options.c` / `bash_completion/picocom` / `picocom.1.md` 更新
   * glibc / musl / macOS / FreeBSD 互換確認と ASan/UBSan 検証
