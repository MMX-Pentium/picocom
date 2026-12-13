#ifndef ENCODING_H
#define ENCODING_H

#include <iconv.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define ENC_PENDING_MAX 16
#define ENC_TIMEOUT_MS  100

typedef struct {
    iconv_t cd;
    bool enabled;
    bool input_is_utf8;
    bool output_is_utf8;
    char from[64];
    char to[64];
    uint8_t pending[ENC_PENDING_MAX];
    size_t pending_len;
    struct timespec pending_since;
    uint64_t error_count;
} encoding_ctx_t;

const char *encoding_detect_local(void);
int encoding_is_raw(const char *name);

int encoding_init(encoding_ctx_t *ctx, const char *from, const char *to);
void encoding_destroy(encoding_ctx_t *ctx);

/*
 * Convert up to in_len bytes from `in` into `out` (capacity `out_cap`).
 * Sets *in_consumed and *out_written.
 * Returns 0 on success (including partial output due to E2BIG or pending EINVAL),
 * or -1 on fatal error.
 */
int encoding_convert(encoding_ctx_t *ctx,
                     const uint8_t *in, size_t in_len,
                     uint8_t *out, size_t out_cap,
                     size_t *in_consumed, size_t *out_written,
                     const struct timespec *now);

/*
 * Returns true if pending bytes have timed out (>= ENC_TIMEOUT_MS).
 */
bool encoding_pending_expired(const encoding_ctx_t *ctx,
                              const struct timespec *now);

/*
 * Remaining milliseconds until pending timeout, or -1 if no pending bytes.
 */
int encoding_pending_timeout_ms(const encoding_ctx_t *ctx,
                                const struct timespec *now);

/*
 * Flush expired pending bytes by emitting replacement for the leading
 * incomplete byte and re-evaluating any remaining pending bytes.
 */
int encoding_flush_timeout(encoding_ctx_t *ctx,
                           const struct timespec *now,
                           uint8_t *out, size_t out_cap,
                           size_t *out_written);

/*
 * Force-flush all remaining pending bytes (e.g., on runtime encoding switch).
 */
int encoding_flush_all(encoding_ctx_t *ctx,
                       uint8_t *out, size_t out_cap,
                       size_t *out_written);

#endif /* ENCODING_H */
