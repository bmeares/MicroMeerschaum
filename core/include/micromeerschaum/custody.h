// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_CUSTODY_H
#define MICROMEERSCHAUM_CUSTODY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "micromeerschaum/alloc.h"
#include "micromeerschaum/journal.h"
#include "micromeerschaum/sender.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Multi-origin durable custody store for a BLE mesh relay.
 * Retains orphan streams under their original (origin, generation, key) across
 * relay reboots using bounded MMJV custody volumes placed via allocator, issues
 * MM_CUSTODY receipts, and drains each held stream upstream in <= capacity
 * batches (e.g. <= 56 KiB for LTE's 60 KiB limit) until MM_DESTINATION permits
 * reclamation. */
typedef struct mm_custody_store mm_custody_store;

typedef bool (*mm_custody_authorize_fn)(void *ctx, uint64_t origin, const mm_stream *stream);

typedef struct {
    uint64_t relay_id;              /* This relay's node ID (issuer of MM_CUSTODY receipts). */
    uint64_t destination;           /* Final destination this relay forwards to. */
    size_t max_streams;             /* Max concurrent orphan streams (0 -> 16). */
    mm_volume_options volume;       /* Per-stream bounded volume geometry (0 -> 16 x 4096). */
    const mm_allocator *allocator;  /* Optional allocator (e.g. PSRAM). */
    mm_custody_authorize_fn authorize; /* Optional per-origin authorization callback. */
    void *authorize_ctx;
    mm_journal_clock clock_fn;      /* Optional UTC clock for relay BLE hop timestamps. */
    void *clock_ctx;
} mm_custody_options;

typedef struct {
    size_t streams_drained;
    size_t batches_sent;
    uint64_t records_confirmed;
} mm_custody_drain_result;

mm_journal_status mm_custody_open(mm_custody_store **out, const char *root_dir,
                                  const mm_custody_options *options);
void mm_custody_close(mm_custody_store *store);

/* Matches mm_relay_accept_fn signature so it plugs directly into mm_relay_client_config. */
mm_journal_status mm_custody_receive(void *store_ctx, uint64_t authenticated_origin,
                                     const uint8_t *batch, size_t batch_len,
                                     uint8_t *reply, size_t reply_cap, size_t *reply_len);

/* Forward all held orphan streams to the final destination in batches strictly
 * bounded by capacity (e.g. <= 56 KiB for LTE), reclaiming confirmed segments.
 *
 * Concurrency contract: callers serializing the store with a mutex may release
 * that mutex across blocking network I/O inside `exchange` and re-acquire it
 * before `exchange` returns so other tasks can call mm_custody_receive(),
 * mm_custody_prune_drained(), or mm_custody_drop() on other slots. The slot
 * actively mid-exchange cannot be evicted, pruned, or dropped (mm_custody_drop
 * returns MM_JOURNAL_BUSY), and re-entrant mm_custody_drain() returns
 * MM_JOURNAL_BUSY. Do not call mm_custody_close() while mm_custody_drain() is
 * active. */
mm_journal_status mm_custody_drain(mm_custody_store *store,
                                   mm_exchange_fn exchange, void *exchange_ctx,
                                   uint8_t *buf, size_t capacity,
                                   size_t max_batches_per_stream,
                                   mm_custody_drain_result *result);

/* Close and unlink all idle drained custody slots (confirmed >= high),
 * updating custody.idx atomically. Returns the number of slots pruned. */
size_t mm_custody_prune_drained(mm_custody_store *store);

/* Operator recovery: atomically remove one custody slot matching
 * (origin, generation, key) and unlink its .mmv volume, even if it holds
 * undelivered or uncertain records. `key` is a NUL-terminated device pipe key.
 * Returns MM_JOURNAL_OK, MM_JOURNAL_NOT_FOUND, MM_JOURNAL_INVALID,
 * MM_JOURNAL_BUSY (if the slot is actively mid-exchange in mm_custody_drain),
 * or MM_JOURNAL_IO if custody.idx cannot be updated durably. */
mm_journal_status mm_custody_drop(mm_custody_store *store, uint64_t origin,
                                  uint64_t generation, const char *key);

size_t mm_custody_stream_count(const mm_custody_store *store);
uint64_t mm_custody_pending_records(const mm_custody_store *store);

#ifdef __cplusplus
}
#endif
#endif
