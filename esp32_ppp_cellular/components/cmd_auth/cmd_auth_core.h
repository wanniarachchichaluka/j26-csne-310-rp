#pragma once
/*
 * Portable core of the command authentication scheme (no ESP-IDF headers):
 * canonical message construction, hex handling, constant-time compare, and a
 * verifier that takes the HMAC function as a parameter so the same code is
 * unit-tested on the host against the Python backend.
 *
 * Message format (fields joined by '\n', decimal integers, no trailing '\n'):
 *   SWITCH:  SG1 device_id command_id SWITCH desired_state issued_at expires_at seq
 *   OTA:     SG1 device_id command_id OTA version size sha256 url manifest_url issued_at expires_at seq
 * manifest_url is the empty string when the command has none.
 * mac = lowercase hex of HMAC-SHA256(device_key, message).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CA_MAC_BYTES 32
#define CA_KEY_BYTES 32
#define CA_CANONICAL_MAX 1100

typedef struct {
    bool        is_ota;
    const char *device_id;       /* the LOCAL device id, never taken from the payload */
    const char *command_id;
    const char *desired_state;   /* SWITCH */
    const char *version;         /* OTA */
    const char *sha256;          /* OTA */
    const char *url;             /* OTA */
    const char *manifest_url;    /* OTA, may be NULL */
    int64_t     size;            /* OTA */
    int64_t     issued_at;
    int64_t     expires_at;
    uint32_t    seq;
} ca_fields_t;

typedef int (*ca_hmac_fn)(const uint8_t *key, size_t key_len,
                          const uint8_t *msg, size_t msg_len,
                          uint8_t out[CA_MAC_BYTES]);

typedef enum {
    CA_OK = 0,
    CA_ERR_FORMAT,     /* a field is missing or contains a newline / does not fit */
    CA_ERR_MAC,        /* MAC does not match */
    CA_ERR_CRYPTO,     /* the HMAC primitive failed */
} ca_result_t;

/* Returns the message length, or 0 if it does not fit or a string contains '\n'. */
size_t ca_build_canonical(const ca_fields_t *f, char *out, size_t cap);

bool ca_hex_decode(const char *hex, uint8_t *out, size_t out_len);
void ca_hex_encode(const uint8_t *in, size_t len, char *out /* 2*len+1 */);
bool ca_ct_equal(const uint8_t *a, const uint8_t *b, size_t n);

ca_result_t ca_verify(const ca_fields_t *f, const uint8_t *key, size_t key_len,
                      const char *mac_hex, ca_hmac_fn hmac);

#ifdef __cplusplus
}
#endif
