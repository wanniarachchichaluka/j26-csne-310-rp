/* Component 4, WP3: signed update description (see c4_desc.h). */
#include "c4_desc.h"
#include <string.h>
#include <stdlib.h>

#ifdef ESP_PLATFORM
#include "psa/crypto.h"
#endif

static const char *const FIELDS[] = { "c4m", "device", "version", "size", "sha256",
                                      "seq", "issued", "expires", "tests" };
#define NFIELDS (sizeof(FIELDS) / sizeof(FIELDS[0]))

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;                                   // upper case is not allowed (same as release.py)
}

/* Exactly 2*n lowercase hex characters -> n bytes. */
static bool hex_to_bytes(const char *v, size_t vlen, uint8_t *out, size_t n)
{
    if (vlen != 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        int hi = hexval(v[2 * i]), lo = hexval(v[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)(hi * 16 + lo);
    }
    return true;
}

/* Plain decimal number, 1..10 digits, fitting in 32 bits. */
static bool to_u32(const char *v, size_t vlen, uint32_t *out)
{
    if (vlen == 0 || vlen > 10) return false;
    uint64_t x = 0;
    for (size_t i = 0; i < vlen; i++) {
        if (v[i] < '0' || v[i] > '9') return false;
        x = x * 10 + (uint64_t)(v[i] - '0');
    }
    if (x > UINT32_MAX) return false;
    *out = (uint32_t)x;
    return true;
}

static bool key_is(const char *k, size_t klen, const char *name)
{
    return klen == strlen(name) && memcmp(k, name, klen) == 0;
}

const char *c4_desc_parse(const char *text, size_t len, c4_desc_t *d)
{
    memset(d, 0, sizeof(*d));
    if (len == 0) return "EMPTY";
    if (len > C4_DESC_MAX) return "TOO_BIG";
    if (memchr(text, '\0', len)) return "ZERO_BYTE";
    if (text[len - 1] != '\n') return "NO_FINAL_NEWLINE";

    size_t idx = 0;                     // next expected signed field
    bool in_sigs = false;
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = (size_t)(nl - p);
        for (size_t i = 0; i < llen; i++) {
            if (p[i] == ' ' || p[i] == '\t' || p[i] == '\r') return "WHITESPACE_OR_CR";
            if ((unsigned char)p[i] < 0x21 || (unsigned char)p[i] > 0x7e) return "NOT_PRINTABLE_ASCII";
        }
        const char *eq = memchr(p, '=', llen);
        if (!eq || eq == p || eq == p + llen - 1) return "NOT_KEY_VALUE";
        const char *k = p, *v = eq + 1;
        size_t klen = (size_t)(eq - p), vlen = llen - klen - 1;

        if (klen > 4 && memcmp(k, "sig_", 4) == 0) {
            if (idx != NFIELDS) return "SIG_BEFORE_ALL_FIELDS";
            if (!in_sigs) {
                d->body_len = (size_t)(p - text);   // the signed part ends here
                in_sigs = true;
            }
            if (key_is(k, klen, "sig_release")) {
                if (d->has_release || d->has_test) return "SIG_ORDER";
                if (!hex_to_bytes(v, vlen, d->sig_release, 64)) return "SIG_RELEASE_FORMAT";
                d->has_release = true;
            } else if (key_is(k, klen, "sig_test")) {
                if (d->has_test) return "SIG_ORDER";
                if (!hex_to_bytes(v, vlen, d->sig_test, 64)) return "SIG_TEST_FORMAT";
                d->has_test = true;
            } else {
                return "UNKNOWN_SIG_LINE";
            }
        } else {
            if (in_sigs) return "FIELD_AFTER_SIG";
            if (idx >= NFIELDS || !key_is(k, klen, FIELDS[idx])) return "FIELD_ORDER";
            bool ok = true;
            switch (idx) {
            case 0: ok = key_is(v, vlen, "1"); break;                               // c4m
            case 1: ok = vlen < sizeof(d->device);                                  // device
                    if (ok) { memcpy(d->device, v, vlen); d->device[vlen] = '\0'; }
                    break;
            case 2: ok = to_u32(v, vlen, &d->version); break;
            case 3: ok = to_u32(v, vlen, &d->size); break;
            case 4: ok = hex_to_bytes(v, vlen, d->sha256, 32); break;
            case 5: ok = to_u32(v, vlen, &d->seq); break;
            case 6: ok = to_u32(v, vlen, &d->issued); break;
            case 7: ok = to_u32(v, vlen, &d->expires); break;
            case 8: if (key_is(v, vlen, "none")) { d->has_tests = false; }
                    else { ok = hex_to_bytes(v, vlen, d->tests, 32); d->has_tests = ok; }
                    break;
            }
            if (!ok) return "FIELD_VALUE";
            idx++;
        }
        p = nl + 1;
    }
    if (idx != NFIELDS) return "MISSING_FIELDS";
    if (!in_sigs) d->body_len = len;
    if (d->expires <= d->issued) return "EXPIRES_NOT_AFTER_ISSUED";
    if (d->expires - d->issued > (uint32_t)C4_DESC_MAX_DAYS * 86400u) return "VALIDITY_TOO_LONG";
    return NULL;
}

const char *c4_sig_name(c4_sig_t s)
{
    switch (s) {
    case C4_SIG_OK:      return "ok";
    case C4_SIG_MISSING: return "missing";
    case C4_SIG_BAD:     return "bad";
    default:             return "error";
    }
}

#ifdef ESP_PLATFORM
c4_sig_t c4_desc_verify(const char *text, const c4_desc_t *d, bool release,
                        const uint8_t *pub, size_t pub_len, int *psa_status)
{
    *psa_status = 0;
    if (release ? !d->has_release : !d->has_test) return C4_SIG_MISSING;
    psa_status_t st = psa_crypto_init();                 // safe to call more than once
    if (st != PSA_SUCCESS) { *psa_status = (int)st; return C4_SIG_ERROR; }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;   // = psa_key_id_t in the ESP-IDF configuration
    st = psa_import_key(&attr, pub, pub_len, &key);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) { *psa_status = (int)st; return C4_SIG_ERROR; }

    st = psa_verify_message(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256),
                            (const uint8_t *)text, d->body_len,
                            release ? d->sig_release : d->sig_test, 64);
    psa_destroy_key(key);
    *psa_status = (int)st;
    if (st == PSA_SUCCESS) return C4_SIG_OK;
    if (st == PSA_ERROR_INVALID_SIGNATURE) return C4_SIG_BAD;
    return C4_SIG_ERROR;
}
#endif
