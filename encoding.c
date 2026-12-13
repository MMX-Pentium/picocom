#define _POSIX_C_SOURCE 200809L

#include "encoding.h"

#include <errno.h>
#include <langinfo.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define ENC_WORK_CHUNK 512

static bool
is_utf8_name(const char *name)
{
    size_t len;
    const char *slash;

    if ( ! name )
        return false;
    slash = strstr(name, "//");
    len = slash ? (size_t)(slash - name) : strlen(name);
    return (len == 5 && strncasecmp(name, "UTF-8", 5) == 0) ||
           (len == 4 && strncasecmp(name, "UTF8", 4) == 0);
}

static size_t
utf8_skip_len(const uint8_t *p, size_t avail)
{
    size_t expected, i;
    uint8_t b;

    if ( avail == 0 )
        return 0;

    b = p[0];
    if ( (b & 0x80) == 0x00 )
        return 1;
    else if ( (b & 0xE0) == 0xC0 )
        expected = 2;
    else if ( (b & 0xF0) == 0xE0 )
        expected = 3;
    else if ( (b & 0xF8) == 0xF0 )
        expected = 4;
    else
        return 1;

    if ( expected > avail )
        expected = avail;

    for ( i = 1; i < expected; i++ ) {
        if ( (p[i] & 0xC0) != 0x80 )
            break;
    }
    return i;
}

static bool
emit_replacement(const encoding_ctx_t *ctx, char **outptr, size_t *outleft)
{
    if ( ctx->output_is_utf8 ) {
        if ( *outleft < 3 )
            return false;
        (*outptr)[0] = (char)0xEF;
        (*outptr)[1] = (char)0xBF;
        (*outptr)[2] = (char)0xBD;
        *outptr += 3;
        *outleft -= 3;
    } else {
        if ( *outleft < 1 )
            return false;
        (*outptr)[0] = '?';
        *outptr += 1;
        *outleft -= 1;
    }
    return true;
}

static int64_t
elapsed_ms(const struct timespec *from, const struct timespec *to)
{
    int64_t sec = (int64_t)to->tv_sec - (int64_t)from->tv_sec;
    int64_t nsec = (int64_t)to->tv_nsec - (int64_t)from->tv_nsec;
    return sec * 1000 + nsec / 1000000;
}

const char *
encoding_detect_local(void)
{
    const char *cs;

    setlocale(LC_CTYPE, "");
    cs = nl_langinfo(CODESET);
    if ( ! cs || cs[0] == '\0' ||
         strcasecmp(cs, "C") == 0 ||
         strcasecmp(cs, "POSIX") == 0 ||
         strcasecmp(cs, "ANSI_X3.4-1968") == 0 ||
         strcasecmp(cs, "US-ASCII") == 0 ||
         strcasecmp(cs, "ASCII") == 0 ||
         strcasecmp(cs, "646") == 0 ) {
        return "UTF-8";
    }
    return cs;
}

int
encoding_is_raw(const char *name)
{
    if ( ! name || name[0] == '\0' )
        return 1;
    return strcasecmp(name, "raw") == 0;
}

int
encoding_init(encoding_ctx_t *ctx, const char *from, const char *to)
{
    iconv_t cd;

    memset(ctx, 0, sizeof(*ctx));
    ctx->cd = (iconv_t)-1;

    if ( encoding_is_raw(from) || encoding_is_raw(to) ) {
        snprintf(ctx->from, sizeof(ctx->from), "raw");
        snprintf(ctx->to, sizeof(ctx->to), "raw");
        ctx->enabled = false;
        return 0;
    }

    cd = iconv_open(to, from);
    if ( cd == (iconv_t)-1 )
        return -1;

    /* Reject non-ASCII-compatible encodings (e.g. UTF-16, UTF-32, EBCDIC) */
    {
        char probe_in[1] = { 'A' };
        char probe_out[8];
        char *pin = probe_in;
        char *pout = probe_out;
        size_t inl = 1, outl = sizeof(probe_out);
        size_t r = iconv(cd, &pin, &inl, &pout, &outl);
        if ( r == (size_t)-1 || inl != 0 ||
             (sizeof(probe_out) - outl) != 1 || probe_out[0] != 'A' ) {
            iconv_close(cd);
            errno = EINVAL;
            return -1;
        }
        iconv(cd, NULL, NULL, NULL, NULL);
    }

    ctx->cd = cd;
    ctx->enabled = true;
    ctx->input_is_utf8 = is_utf8_name(from);
    ctx->output_is_utf8 = is_utf8_name(to);
    snprintf(ctx->from, sizeof(ctx->from), "%s", from);
    snprintf(ctx->to, sizeof(ctx->to), "%s", to);
    return 0;
}

void
encoding_destroy(encoding_ctx_t *ctx)
{
    if ( ctx->enabled && ctx->cd != (iconv_t)-1 )
        iconv_close(ctx->cd);
    memset(ctx, 0, sizeof(*ctx));
    ctx->cd = (iconv_t)-1;
}

int
encoding_convert(encoding_ctx_t *ctx,
                 const uint8_t *in, size_t in_len,
                 uint8_t *out, size_t out_cap,
                 size_t *in_consumed, size_t *out_written,
                 const struct timespec *now)
{
    uint8_t work[ENC_PENDING_MAX + ENC_WORK_CHUNK];
    size_t orig_pending = ctx->pending_len;
    size_t chunk_len;
    size_t work_len;
    char *inptr;
    size_t inleft;
    char *outptr;
    size_t outleft;
    bool saved_pending = false;

    *in_consumed = 0;
    *out_written = 0;

    if ( ! ctx->enabled ) {
        size_t n = (in_len < out_cap) ? in_len : out_cap;
        if ( n > 0 )
            memcpy(out, in, n);
        *in_consumed = n;
        *out_written = n;
        return 0;
    }

    chunk_len = (in_len > ENC_WORK_CHUNK) ? ENC_WORK_CHUNK : in_len;
    if ( orig_pending == 0 && chunk_len == 0 )
        return 0;

    if ( orig_pending > 0 )
        memcpy(work, ctx->pending, orig_pending);
    if ( chunk_len > 0 )
        memcpy(work + orig_pending, in, chunk_len);
    work_len = orig_pending + chunk_len;

    inptr = (char *)work;
    inleft = work_len;
    outptr = (char *)out;
    outleft = out_cap;

    while ( inleft > 0 ) {
        size_t r = iconv(ctx->cd, &inptr, &inleft, &outptr, &outleft);
        if ( r != (size_t)-1 ) {
            ctx->error_count += (uint64_t)r;
            break;
        }
        if ( errno == E2BIG ) {
            break;
        } else if ( errno == EINVAL ) {
            if ( inleft <= ENC_PENDING_MAX ) {
                memcpy(ctx->pending, inptr, inleft);
                ctx->pending_len = inleft;
                if ( now && (orig_pending == 0 || inptr != (char *)work) )
                    ctx->pending_since = *now;
                saved_pending = true;
                break;
            }
            /* Abnormally long incomplete sequence: treat leading byte as invalid */
            if ( ! emit_replacement(ctx, &outptr, &outleft) )
                break;
            ctx->error_count++;
            inptr++;
            inleft--;
        } else if ( errno == EILSEQ ) {
            size_t skip;
            if ( ! emit_replacement(ctx, &outptr, &outleft) )
                break;
            ctx->error_count++;
            skip = ctx->input_is_utf8
                       ? utf8_skip_len((const uint8_t *)inptr, inleft)
                       : 1;
            inptr += skip;
            inleft -= skip;
        } else {
            return -1;
        }
    }

    if ( saved_pending ) {
        *in_consumed = chunk_len;
    } else {
        size_t consumed = (size_t)(inptr - (char *)work);
        if ( consumed < orig_pending ) {
            size_t rem = orig_pending - consumed;
            memmove(ctx->pending, work + consumed, rem);
            ctx->pending_len = rem;
            *in_consumed = 0;
        } else {
            ctx->pending_len = 0;
            *in_consumed = consumed - orig_pending;
        }
    }

    *out_written = (size_t)(outptr - (char *)out);
    return 0;
}

bool
encoding_pending_expired(const encoding_ctx_t *ctx, const struct timespec *now)
{
    if ( ! ctx->enabled || ctx->pending_len == 0 || ! now )
        return false;
    return elapsed_ms(&ctx->pending_since, now) >= ENC_TIMEOUT_MS;
}

int
encoding_pending_timeout_ms(const encoding_ctx_t *ctx,
                            const struct timespec *now)
{
    long el, rem;

    if ( ! ctx->enabled || ctx->pending_len == 0 || ! now )
        return -1;
    el = elapsed_ms(&ctx->pending_since, now);
    rem = (long)ENC_TIMEOUT_MS - el;
    return (rem > 0) ? (int)rem : 0;
}

int
encoding_flush_timeout(encoding_ctx_t *ctx, const struct timespec *now,
                       uint8_t *out, size_t out_cap, size_t *out_written)
{
    char *outptr = (char *)out;
    size_t outleft = out_cap;
    size_t dummy_in = 0, dummy_out = 0;

    *out_written = 0;
    if ( ! encoding_pending_expired(ctx, now) )
        return 0;

    if ( ! emit_replacement(ctx, &outptr, &outleft) )
        return 0;
    ctx->error_count++;

    ctx->pending_len--;
    if ( ctx->pending_len > 0 ) {
        memmove(ctx->pending, ctx->pending + 1, ctx->pending_len);
        ctx->pending_since = *now;
        if ( encoding_convert(ctx, NULL, 0,
                              (uint8_t *)outptr, outleft,
                              &dummy_in, &dummy_out, now) < 0 )
            return -1;
        outptr += dummy_out;
    }

    *out_written = (size_t)(outptr - (char *)out);
    return 0;
}

int
encoding_flush_all(encoding_ctx_t *ctx,
                   uint8_t *out, size_t out_cap, size_t *out_written)
{
    char *outptr = (char *)out;
    size_t outleft = out_cap;
    struct timespec now = {0, 0};

    *out_written = 0;
    if ( ! ctx->enabled )
        return 0;

    while ( ctx->pending_len > 0 ) {
        size_t dummy_in = 0, dummy_out = 0;
        if ( ! emit_replacement(ctx, &outptr, &outleft) )
            break;
        ctx->error_count++;
        ctx->pending_len--;
        if ( ctx->pending_len > 0 ) {
            memmove(ctx->pending, ctx->pending + 1, ctx->pending_len);
            if ( encoding_convert(ctx, NULL, 0,
                                  (uint8_t *)outptr, outleft,
                                  &dummy_in, &dummy_out, &now) < 0 )
                return -1;
            outptr += dummy_out;
            outleft -= dummy_out;
        }
    }

    /* Reset any shift state to initial state */
    iconv(ctx->cd, NULL, NULL, &outptr, &outleft);

    *out_written = (size_t)(outptr - (char *)out);
    return 0;
}
