/* Component 4, WP3: signed update description (parser and signature check).
 *
 * The description is a short text file published next to the firmware image:
 *   c4m=1 / device= / version= / size= / sha256= / seq= / issued= / expires= / tests=
 *   sig_release= / sig_test=
 * Both signatures are ECDSA P-256 (raw r||s, 64 bytes as 128 hex characters) over every
 * byte before the first "sig_" line. tools/release.py writes it with the same rules. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define C4_DESC_MAX     1024                    // a description larger than this is refused
#define C4_DEVICE       "solargrid-c4-esp32"    // this board type
#define C4_DESC_MAX_DAYS 90

typedef struct {
    char     device[40];
    uint32_t version, size, seq, issued, expires;
    uint8_t  sha256[32];
    bool     has_tests;          // false when tests=none
    uint8_t  tests[32];
    bool     has_release, has_test;
    uint8_t  sig_release[64], sig_test[64];
    size_t   body_len;           // signed part: bytes before the first sig_ line
} c4_desc_t;

/* Strict parse of text[0..len). Returns NULL on success, otherwise a short reason text. */
const char *c4_desc_parse(const char *text, size_t len, c4_desc_t *d);

typedef enum { C4_SIG_OK = 0, C4_SIG_MISSING, C4_SIG_BAD, C4_SIG_ERROR } c4_sig_t;
const char *c4_sig_name(c4_sig_t s);

#ifdef ESP_PLATFORM
/* Check one signature over the signed part with a 65-byte raw P-256 public key (PSA Crypto). */
c4_sig_t c4_desc_verify(const char *text, const c4_desc_t *d, bool release,
                        const uint8_t *pub, size_t pub_len, int *psa_status);
#endif
