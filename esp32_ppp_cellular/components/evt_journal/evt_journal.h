#pragma once
/*
 * Crash-safe store-and-forward journal for LOCAL events (LOCAL_TRIP, AUTO_RESTORE).
 *
 * A local event is written to NVS FIRST and then delivered by a drain task, one
 * message at a time, in order. An entry is erased only after the broker's PUBACK
 * for it. So a trip or restore that happens while cellular is down, or just
 * before a reset, is still reported (at least once) when MQTT is back.
 *
 * Capacity is EVJ_SLOTS entries; when full the OLDEST undelivered entry is
 * overwritten and counted in evt_journal_get_dropped().
 * The event payload and topic are unchanged; delivered entries carry one extra
 * field, "journaled":true.
 */
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t evt_journal_init(void);               /* starts the drain task; safe to call twice */
bool      evt_journal_put(const char *payload); /* true = stored (and will be delivered) */
uint32_t  evt_journal_get_pending(void);
uint32_t  evt_journal_get_dropped(void);
uint32_t  evt_journal_get_delivered(void);

#ifdef __cplusplus
}
#endif
