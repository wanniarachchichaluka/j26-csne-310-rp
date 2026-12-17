#include "evt_journal_core.h"

#include <string.h>

uint32_t evj_crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];

        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }

    return ~crc;
}

bool evj_encode(evj_record_t *rec, uint32_t seq, const char *payload)
{
    if (rec == NULL || payload == NULL) {
        return false;
    }

    size_t n = strlen(payload);

    if (n == 0 || n >= EVJ_PAYLOAD_MAX) {
        return false;
    }

    memset(rec, 0, sizeof(*rec));
    rec->magic = EVJ_MAGIC;
    rec->seq = seq;
    rec->len = (uint16_t)n;
    memcpy(rec->payload, payload, n);
    rec->crc = evj_crc32(rec, offsetof(evj_record_t, crc));
    return true;
}

bool evj_validate(const evj_record_t *rec)
{
    if (rec == NULL || rec->magic != EVJ_MAGIC || rec->len == 0 ||
        rec->len >= EVJ_PAYLOAD_MAX || rec->payload[rec->len] != '\0') {
        return false;
    }

    return rec->crc == evj_crc32(rec, offsetof(evj_record_t, crc));
}
