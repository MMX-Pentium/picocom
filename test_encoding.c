#include "encoding.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_raw_passthrough(void)
{
    encoding_ctx_t ctx;
    const uint8_t in[] = { 'A', 0x00, 0x82, 0xA0, 'Z' };
    uint8_t out[32];
    size_t cons = 0, writ = 0;
    struct timespec now = { 1, 0 };

    assert(encoding_init(&ctx, "raw", "UTF-8") == 0);
    assert(!ctx.enabled);
    assert(encoding_convert(&ctx, in, sizeof(in), out, sizeof(out),
                            &cons, &writ, &now) == 0);
    assert(cons == sizeof(in));
    assert(writ == sizeof(in));
    assert(memcmp(in, out, sizeof(in)) == 0);
    encoding_destroy(&ctx);
}

static void
test_cp932_roundtrip_and_split(void)
{
    encoding_ctx_t rx, tx;
    const uint8_t cp932_aiu[] = { 0x82, 0xA0, 0x82, 0xA2, 0x82, 0xA4 };
    const uint8_t utf8_aiu[]  = {
        0xE3, 0x81, 0x82,
        0xE3, 0x81, 0x84,
        0xE3, 0x81, 0x86
    };
    uint8_t rx_out[64], tx_out[64];
    size_t rx_total = 0, tx_total = 0;
    struct timespec now = { 10, 0 };

    assert(encoding_init(&rx, "CP932", "UTF-8") == 0);
    assert(encoding_init(&tx, "UTF-8", "CP932") == 0);

    /* Feed CP932 1 byte at a time */
    for ( size_t i = 0; i < sizeof(cp932_aiu); i++ ) {
        size_t cons = 0, writ = 0;
        assert(encoding_convert(&rx, &cp932_aiu[i], 1,
                                rx_out + rx_total, sizeof(rx_out) - rx_total,
                                &cons, &writ, &now) == 0);
        assert(cons == 1);
        rx_total += writ;
    }
    assert(rx.pending_len == 0);
    assert(rx_total == sizeof(utf8_aiu));
    assert(memcmp(rx_out, utf8_aiu, sizeof(utf8_aiu)) == 0);

    /* Feed UTF-8 1 byte at a time */
    for ( size_t i = 0; i < sizeof(utf8_aiu); i++ ) {
        size_t cons = 0, writ = 0;
        assert(encoding_convert(&tx, &utf8_aiu[i], 1,
                                tx_out + tx_total, sizeof(tx_out) - tx_total,
                                &cons, &writ, &now) == 0);
        assert(cons == 1);
        tx_total += writ;
    }
    assert(tx.pending_len == 0);
    assert(tx_total == sizeof(cp932_aiu));
    assert(memcmp(tx_out, cp932_aiu, sizeof(cp932_aiu)) == 0);

    encoding_destroy(&rx);
    encoding_destroy(&tx);
}

static void
test_einval_timeout_flush(void)
{
    encoding_ctx_t rx;
    const uint8_t lead = 0x82;
    uint8_t out[16];
    size_t cons = 0, writ = 0;
    struct timespec t0 = { 100, 0 };
    struct timespec t50 = { 100, 50 * 1000000L };
    struct timespec t100 = { 100, 100 * 1000000L };

    assert(encoding_init(&rx, "CP932", "UTF-8") == 0);
    assert(encoding_convert(&rx, &lead, 1, out, sizeof(out),
                            &cons, &writ, &t0) == 0);
    assert(cons == 1 && writ == 0 && rx.pending_len == 1);

    assert(!encoding_pending_expired(&rx, &t50));
    assert(encoding_pending_timeout_ms(&rx, &t50) == 50);

    assert(encoding_pending_expired(&rx, &t100));
    assert(encoding_flush_timeout(&rx, &t100, out, sizeof(out), &writ) == 0);
    assert(rx.pending_len == 0);
    assert(rx.error_count == 1);
    assert(writ == 3);
    assert(out[0] == 0xEF && out[1] == 0xBF && out[2] == 0xBD);

    encoding_destroy(&rx);
}

static void
test_eilseq_utf8_codepoint_skip_and_nul(void)
{
    encoding_ctx_t tx;
    /* U+1F600 (4-byte emoji) + 'A' + NUL + "あ" */
    const uint8_t in[] = {
        0xF0, 0x9F, 0x98, 0x80,
        'A', 0x00,
        0xE3, 0x81, 0x82
    };
    const uint8_t expected[] = { '?', 'A', 0x00, 0x82, 0xA0 };
    uint8_t out[32];
    size_t cons = 0, writ = 0;
    struct timespec now = { 1, 0 };

    assert(encoding_init(&tx, "UTF-8", "CP932") == 0);
    assert(encoding_convert(&tx, in, sizeof(in), out, sizeof(out),
                            &cons, &writ, &now) == 0);
    assert(cons == sizeof(in));
    assert(writ == sizeof(expected));
    assert(memcmp(out, expected, sizeof(expected)) == 0);
    assert(tx.error_count == 1);

    encoding_destroy(&tx);
}

static void
test_e2big_small_output_buffer(void)
{
    encoding_ctx_t rx;
    const uint8_t in[] = { 0x82, 0xA0, 0x82, 0xA2, 0x82, 0xA4 };
    const uint8_t expected[] = {
        0xE3, 0x81, 0x82,
        0xE3, 0x81, 0x84,
        0xE3, 0x81, 0x86
    };
    uint8_t out[64];
    size_t off = 0, out_total = 0;
    struct timespec now = { 1, 0 };

    assert(encoding_init(&rx, "CP932", "UTF-8") == 0);
    while ( off < sizeof(in) ) {
        uint8_t chunk[4];
        size_t cons = 0, writ = 0;
        assert(encoding_convert(&rx, in + off, sizeof(in) - off,
                                chunk, sizeof(chunk),
                                &cons, &writ, &now) == 0);
        assert(cons > 0 || writ > 0);
        memcpy(out + out_total, chunk, writ);
        out_total += writ;
        off += cons;
    }
    assert(out_total == sizeof(expected));
    assert(memcmp(out, expected, sizeof(expected)) == 0);

    encoding_destroy(&rx);
}

static void
test_review_edge_cases(void)
{
    encoding_ctx_t ctx;
    uint8_t out[4096];
    size_t cons = 0, writ = 0;
    struct timespec t0 = { 10, 0 };
    struct timespec t60 = { 10, 60 * 1000000L };
    struct timespec t100 = { 10, 100 * 1000000L };

    /* 1. Reject non-ASCII-compatible encoding (UTF-16LE) */
    assert(encoding_init(&ctx, "UTF-16LE", "UTF-8") < 0);

    /* 2. Invalid UTF-8 lead followed by valid ASCII 'A' must not eat 'A' */
    {
        const uint8_t in[] = { 0xE3, 'A' };
        assert(encoding_init(&ctx, "UTF-8", "CP932") == 0);
        assert(encoding_convert(&ctx, in, sizeof(in), out, sizeof(out),
                                &cons, &writ, &t0) == 0);
        assert(cons == 2 && writ == 2);
        assert(out[0] == '?' && out[1] == 'A');
        encoding_destroy(&ctx);
    }

    /* 3. Pending timestamp must not reset when 0 bytes consumed */
    {
        const uint8_t lead = 0xE3;
        const uint8_t cont = 0x81;
        assert(encoding_init(&ctx, "UTF-8", "CP932") == 0);
        assert(encoding_convert(&ctx, &lead, 1, out, sizeof(out),
                                &cons, &writ, &t0) == 0);
        assert(ctx.pending_len == 1);
        assert(encoding_convert(&ctx, &cont, 1, out, sizeof(out),
                                &cons, &writ, &t60) == 0);
        assert(ctx.pending_len == 2);
        /* Still anchored at t0, so expired at t100 */
        assert(encoding_pending_expired(&ctx, &t100));
        encoding_destroy(&ctx);
    }

    /* 4. Large input > 512 bytes (2048 bytes of CP932 "あ" x 1024) */
    {
        uint8_t big_in[2048];
        size_t off = 0, total_out = 0;
        for ( size_t i = 0; i < sizeof(big_in); i += 2 ) {
            big_in[i] = 0x82;
            big_in[i + 1] = 0xA0;
        }
        assert(encoding_init(&ctx, "CP932", "UTF-8") == 0);
        while ( off < sizeof(big_in) ) {
            assert(encoding_convert(&ctx, big_in + off, sizeof(big_in) - off,
                                    out + total_out, sizeof(out) - total_out,
                                    &cons, &writ, &t0) == 0);
            assert(cons > 0);
            off += cons;
            total_out += writ;
        }
        assert(total_out == 1024 * 3);
        encoding_destroy(&ctx);
    }
}

int
main(void)
{
    test_raw_passthrough();
    test_cp932_roundtrip_and_split();
    test_einval_timeout_flush();
    test_eilseq_utf8_codepoint_skip_and_nul();
    test_e2big_small_output_buffer();
    test_review_edge_cases();
    printf("All encoding unit tests passed! (local=%s)\n",
           encoding_detect_local());
    return 0;
}
