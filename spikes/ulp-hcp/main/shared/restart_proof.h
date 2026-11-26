// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <string.h>
#include "probe.h"

// Retain exactly the fields used by the survival predicate, not an aggregate
// completion claim. The main CPU seals these records in its separate RTC area.
typedef struct {
    uint32_t magic, cookie, entries, samples, rtc_ticks, max_rtc_gap;
    uint32_t pin_faults, stack_faults, hcp_enabled;
} poc_restart_snapshot;
typedef struct {
    uint32_t             nonce, index, reset_reason, pass;
    poc_restart_snapshot before, after;
} poc_restart_receipt;

static inline poc_restart_snapshot poc_restart_take(const poc_report* r) {
    poc_restart_snapshot s = {r->magic,      r->cookie,       r->entries,
                              r->samples,    r->rtc_ticks,    r->max_rtc_gap,
                              r->pin_faults, r->stack_faults, r->hcp_enabled};
    return s;
}
static inline poc_report poc_restart_expand(const poc_restart_snapshot* s) {
    poc_report r   = {};
    r.magic        = s->magic;
    r.cookie       = s->cookie;
    r.entries      = s->entries;
    r.samples      = s->samples;
    r.rtc_ticks    = s->rtc_ticks;
    r.max_rtc_gap  = s->max_rtc_gap;
    r.pin_faults   = s->pin_faults;
    r.stack_faults = s->stack_faults;
    r.hcp_enabled  = s->hcp_enabled;
    return r;
}
static inline int poc_restart_receipt_valid(const poc_restart_receipt* receipt, uint32_t nonce,
                                            uint32_t cookie, unsigned index, uint32_t limit) {
    if (!nonce || !cookie || !limit || index < 1 || index > POC_REQUIRED_RESTARTS ||
        receipt->nonce != nonce || receipt->index != index || receipt->reset_reason != 3 ||
        receipt->pass != 1 || receipt->before.pin_faults || receipt->before.stack_faults ||
        receipt->before.hcp_enabled || receipt->before.max_rtc_gap > receipt->after.max_rtc_gap)
        return 0;
    const poc_report before = poc_restart_expand(&receipt->before);
    const poc_report after  = poc_restart_expand(&receipt->after);
    return poc_survived(&before, &after, cookie, limit);
}
static inline int poc_restart_set_valid(const poc_restart_receipt* receipts, uint32_t nonce,
                                        uint32_t cookie, uint32_t limit) {
    for (unsigned i = 0; i < POC_REQUIRED_RESTARTS; ++i) {
        if (!poc_restart_receipt_valid(&receipts[i], nonce, cookie, i + 1, limit)) return 0;
        if (i) {
            const uint32_t samples = receipts[i].before.samples - receipts[i - 1].after.samples;
            const uint32_t ticks   = receipts[i].before.rtc_ticks - receipts[i - 1].after.rtc_ticks;
            if (!samples || samples >= 1000000 || !ticks || ticks >= 2000000 ||
                receipts[i].before.max_rtc_gap < receipts[i - 1].after.max_rtc_gap)
                return 0;
        }
    }
    return 1;
}
static inline int poc_restart_nonce(const char* text, uint32_t* out) {
    if (!text || !out || strlen(text) != 16 || memcmp(text, "survive ", 8)) return 0;
    uint32_t n = 0;
    for (unsigned i = 8; i < 16; ++i) {
        const unsigned c = (unsigned char)text[i];
        unsigned       v;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'a' && c <= 'f')
            v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        else
            return 0;
        n = (n << 4U) | v;
    }
    if (!n) return 0;
    *out = n;
    return 1;
}
