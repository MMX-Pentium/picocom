#!/usr/bin/env python3
"""End-to-end PTY integration tests for picocom built-in encoding support."""

import fcntl
import os
import pty
import select
import struct
import subprocess
import tempfile
import termios
import time

PICOCOM = os.path.abspath("./picocom")


def set_raw(fd: int) -> None:
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] |= termios.CS8 | termios.CLOCAL | termios.CREAD
    attrs[3] = 0
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def read_until(fd: int, needle: bytes, timeout: float = 3.0) -> bytes:
    buf = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rem = max(0.01, deadline - time.monotonic())
        r, _, _ = select.select([fd], [], [], rem)
        if r:
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            if b"\x1b[6n" in chunk:
                os.write(fd, b"\x1b[1;80R" if b"\x1b[999C" in chunk else b"\x1b[1;1R")
            buf.extend(chunk)
            if needle in buf:
                return bytes(buf)
    raise AssertionError(f"Timeout waiting for {needle!r}; got {bytes(buf)!r}")


def read_exact_bytes(fd: int, expected: bytes, timeout: float = 3.0) -> bytes:
    buf = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and len(buf) < len(expected):
        rem = max(0.01, deadline - time.monotonic())
        r, _, _ = select.select([fd], [], [], rem)
        if r:
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            buf.extend(chunk)
    assert bytes(buf) == expected, f"Expected {expected!r}, got {bytes(buf)!r}"
    return bytes(buf)


def test_cli_validation() -> None:
    r1 = subprocess.run(
        [PICOCOM, "--encoding", "NO_SUCH_ENCODING_XYZ", "/dev/null"],
        capture_output=True,
        text=True,
    )
    assert r1.returncode != 0, "Expected non-zero exit for invalid encoding"
    assert "Invalid or unsupported --encoding" in r1.stderr

    r2 = subprocess.run(
        [PICOCOM, "--encoding", "CP932", "--imap", "8bithex", "/dev/null"],
        capture_output=True,
        text=True,
    )
    assert r2.returncode != 0, "Expected non-zero exit for --imap 8bithex conflict"
    assert "8bithex" in r2.stderr

    r3 = subprocess.run(
        [PICOCOM, "--encoding", "CP932", "--omap", "8bithex", "/dev/null"],
        capture_output=True,
        text=True,
    )
    assert r3.returncode != 0, "Expected non-zero exit for --omap 8bithex conflict"
    assert "8bithex" in r3.stderr

    r4 = subprocess.run(
        [PICOCOM, "--encoding", "UTF-16LE", "/dev/null"],
        capture_output=True,
        text=True,
    )
    assert r4.returncode != 0, "Expected non-zero exit for non-ASCII-compatible UTF-16LE"

    r5 = subprocess.run(
        [PICOCOM, "-C", "NO_SUCH_ENCODING_XYZ", "/dev/null"],
        capture_output=True,
        text=True,
    )
    assert r5.returncode != 0, "Expected non-zero exit for invalid -C encoding"
    assert "Invalid or unsupported --encoding" in r5.stderr


def test_pty_end_to_end() -> None:
    term_m, term_s = pty.openpty()
    ser_m, ser_s = pty.openpty()
    set_raw(term_m)
    set_raw(term_s)
    set_raw(ser_m)
    set_raw(ser_s)
    fcntl.ioctl(term_s, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
    ser_slave_name = os.ttyname(ser_s)

    with tempfile.NamedTemporaryFile(delete=False) as lf:
        log_path = lf.name

    env = os.environ.copy()
    env["LC_ALL"] = "C.UTF-8"
    env["TERM"] = "xterm"

    proc = subprocess.Popen(
        [
            PICOCOM,
            "--noinit",
            "--noreset",
            "--nolock",
            "--encoding",
            "CP932",
            "--logfile",
            log_path,
            ser_slave_name,
        ],
        stdin=term_s,
        stdout=term_s,
        stderr=term_s,
        env=env,
        close_fds=True,
    )
    os.close(term_s)
    os.close(ser_s)

    try:
        read_until(term_m, b"Terminal ready")

        # 1. Split 1-byte CP932 RX -> UTF-8 on terminal
        cp932_msg = "日本語テスト".encode("cp932")
        for b in cp932_msg:
            os.write(ser_m, bytes([b]))
            time.sleep(0.005)
        read_until(term_m, "日本語テスト".encode("utf-8"))

        # 2. UTF-8 TX -> CP932 on serial
        tx_text = "送信テスト"
        os.write(term_m, tx_text.encode("utf-8"))
        read_exact_bytes(ser_m, tx_text.encode("cp932"))

        # 3. EINVAL timeout flush (lone 0x82 -> U+FFFD after ~100ms)
        os.write(ser_m, b"\x82")
        read_until(term_m, "\ufffd".encode("utf-8"), timeout=1.5)

        # 4. Write hex (C-a C-w) bypasses encoding
        os.write(term_m, b"\x01\x17")  # C-a C-w
        read_until(term_m, b"*** hex: ")
        os.write(term_m, b"82 a0\r")
        read_until(term_m, b"*** wrote 2 bytes ***")
        read_exact_bytes(ser_m, b"\x82\xa0")

        # 5. Status check (C-a C-v)
        os.write(term_m, b"\x01\x16")  # C-a C-v
        read_until(term_m, b"*** encoding: CP932 (local: UTF-8)")

        # 6. Runtime switch C-a C-e -> EUC-JP
        os.write(term_m, b"\x01\x05")  # C-a C-e
        read_until(term_m, b"*** encoding: ")
        os.write(term_m, b"EUC-JP\r")
        read_until(term_m, b"*** encoding: EUC-JP (local: UTF-8) ***")

        os.write(ser_m, "切替成功".encode("euc-jp"))
        read_until(term_m, "切替成功".encode("utf-8"))
        os.write(term_m, "逆方向".encode("utf-8"))
        read_exact_bytes(ser_m, "逆方向".encode("euc-jp"))

        # 7. Invalid runtime switch -> rollback keeps EUC-JP
        os.write(term_m, b"\x01\x05")  # C-a C-e
        read_until(term_m, b"*** encoding: ")
        os.write(term_m, b"INVALID_ENC_999\r")
        read_until(term_m, b"*** Invalid encoding: INVALID_ENC_999 ***")
        os.write(ser_m, "継続".encode("euc-jp"))
        read_until(term_m, "継続".encode("utf-8"))

        # 8. Switch to raw -> passthrough
        os.write(term_m, b"\x01\x05")  # C-a C-e
        read_until(term_m, b"*** encoding: ")
        os.write(term_m, b"raw\r")
        read_until(term_m, b"*** encoding: raw (local: UTF-8) ***")
        os.write(ser_m, b"\x82\xa0")
        read_until(term_m, b"\x82\xa0")

        # Exit cleanly (C-a C-x)
        os.write(term_m, b"\x01\x18")
        proc.wait(timeout=5.0)
        assert proc.returncode == 0, f"picocom exited with {proc.returncode}"

        # 9. Verify logfile recorded raw bytes untouched
        with open(log_path, "rb") as f:
            logged = f.read()
        expected_log = (
            cp932_msg
            + b"\x82"
            + "切替成功".encode("euc-jp")
            + "継続".encode("euc-jp")
            + b"\x82\xa0"
        )
        assert logged == expected_log, f"Logfile mismatch: {logged!r} != {expected_log!r}"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        os.close(term_m)
        os.close(ser_m)
        if os.path.exists(log_path):
            os.unlink(log_path)


if __name__ == "__main__":
    test_cli_validation()
    test_pty_end_to_end()
    print("All PTY integration tests passed!")
