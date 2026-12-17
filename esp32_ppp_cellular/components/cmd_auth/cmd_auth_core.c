#include "cmd_auth_core.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static bool has_newline(const char *s)
{
    return s != NULL && strchr(s, '\n') != NULL;
}

static int append(char *out, size_t cap, size_t *used, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

#include <stdarg.h>
static int append(char *out, size_t cap, size_t *used, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *used, cap - *used, fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t)n >= cap - *used) {
        return -1;
    }

    *used += (size_t)n;
    return 0;
}

size_t ca_build_canonical(const ca_fields_t *f, char *out, size_t cap)
{
    if (f == NULL || out == NULL || cap == 0 ||
        f->device_id == NULL || f->command_id == NULL) {
        return 0;
    }

    if (has_newline(f->device_id) || has_newline(f->command_id)) {
        return 0;
    }

    size_t used = 0;
    out[0] = '\0';

    if (append(out, cap, &used, "SG1\n%s\n%s\n", f->device_id, f->command_id) != 0) {
        return 0;
    }

    if (!f->is_ota) {
        if (f->desired_state == NULL || has_newline(f->desired_state)) {
            return 0;
        }
        if (append(out, cap, &used, "SWITCH\n%s\n%" PRId64 "\n%" PRId64 "\n%" PRIu32,
                   f->desired_state, f->issued_at, f->expires_at, f->seq) != 0) {
            return 0;
        }
    } else {
        if (f->version == NULL || f->sha256 == NULL || f->url == NULL ||
            has_newline(f->version) || has_newline(f->sha256) ||
            has_newline(f->url) || has_newline(f->manifest_url)) {
            return 0;
        }
        if (append(out, cap, &used,
                   "OTA\n%s\n%" PRId64 "\n%s\n%s\n%s\n%" PRId64 "\n%" PRId64 "\n%" PRIu32,
                   f->version, f->size, f->sha256, f->url,
                   f->manifest_url != NULL ? f->manifest_url : "",
                   f->issued_at, f->expires_at, f->seq) != 0) {
            return 0;
        }
    }

    return used;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool ca_hex_decode(const char *hex, uint8_t *out, size_t out_len)
{
    if (hex == NULL || out == NULL || strlen(hex) != out_len * 2) {
        return false;
    }

    for (size_t i = 0; i < out_len; i++) {
        int hi = hexval(hex[2 * i]);
        int lo = hexval(hex[2 * i + 1]);

        if (hi < 0 || lo < 0) {
            return false;
        }

        out[i] = (uint8_t)((hi << 4) | lo);
    }

    return true;
}

void ca_hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";

    for (size_t i = 0; i < len; i++) {
        out[2 * i] = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 0x0f];
    }

    out[2 * len] = '\0';
}

bool ca_ct_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;

    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }

    return diff == 0;
}

ca_result_t ca_verify(const ca_fields_t *f, const uint8_t *key, size_t key_len,
                      const char *mac_hex, ca_hmac_fn hmac)
{
    char msg[CA_CANONICAL_MAX];
    uint8_t given[CA_MAC_BYTES];
    uint8_t expect[CA_MAC_BYTES];

    if (f == NULL || key == NULL || mac_hex == NULL || hmac == NULL) {
        return CA_ERR_FORMAT;
    }

    size_t n = ca_build_canonical(f, msg, sizeof(msg));

    if (n == 0 || !ca_hex_decode(mac_hex, given, sizeof(given))) {
        return CA_ERR_FORMAT;
    }

    if (hmac(key, key_len, (const uint8_t *)msg, n, expect) != 0) {
        return CA_ERR_CRYPTO;
    }

    return ca_ct_equal(given, expect, sizeof(given)) ? CA_OK : CA_ERR_MAC;
}
