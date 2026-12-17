#pragma once
/* Portable record format of the event journal (host-testable, no ESP-IDF headers). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EVJ_SLOTS        8
#define EVJ_PAYLOAD_MAX  384
#define EVJ_MAGIC        0x4A565345u   /* "ESVJ" */

typedef struct {
    uint32_t magic;
    uint32_t seq;                      /* strictly increasing, slot = seq % EVJ_SLOTS */
    uint16_t len;
    uint16_t reserved;
    char     payload[EVJ_PAYLOAD_MAX];
    uint32_t crc;                      /* CRC-32 of every byte before this field */
} evj_record_t;

uint32_t evj_crc32(const void *data, size_t len);
bool     evj_encode(evj_record_t *rec, uint32_t seq, const char *payload);
bool     evj_validate(const evj_record_t *rec);

#ifdef __cplusplus
}
#endif
