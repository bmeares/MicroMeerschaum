// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_BUFFERED_H
#define MICROMEERSCHAUM_BUFFERED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "micromeerschaum/alloc.h"
#include "micromeerschaum/journal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Buffered write path with a declared flush window (e.g. 30 s) over an
 * mm_journal. A single producer appends lock-free to a caller-placed PSRAM
 * ring; a single consumer calls mm_buffered_flush() periodically (or when
 * need_flush triggers) to fsync contiguous runs to disk.
 *
 * Disk remains the sole authority for readers, mm_journal_high(), batches and
 * receipts. Unflushed ring bytes are never visible to readers and are only
 * consumed from the ring after durable fsync succeeds (preserving them across
 * SD write failures and failover to flash). */
typedef struct mm_buffered_journal mm_buffered_journal;

/* Controls whether ring overflow synthesizes binary v1 MM_KIND_LOSS
 * (MM_LOSS_MISSED) wire records when ring space returns.
 *
 * A journal stack can synthesize two binary v1 MM_KIND_LOSS record kinds:
 *   - MM_LOSS_EVICTED on multi-medium retire/skip gaps, gated by
 *     mm_multi_options.emit_gap_loss.
 *   - MM_LOSS_MISSED on buffered ring overflow, gated by missed_loss below.
 *
 * With the zero-initialized default MM_BUFFERED_LOSS_INHERIT, a single flag
 * (mm_multi_options.emit_gap_loss = false) suppresses both synthesized binary
 * loss record kinds on a multi-medium journal; on non-multi journals (directory
 * or MMJV volume), INHERIT emits MM_LOSS_MISSED unless explicitly suppressed.
 * Dropped samples are always counted in mm_buffered_stats.ring_drops. */
typedef enum {
    MM_BUFFERED_LOSS_INHERIT = 0, /* Match underlying multi-medium emit_gap_loss (emit on non-multi journals). */
    MM_BUFFERED_LOSS_EMIT = 1,    /* Always emit MM_LOSS_MISSED records after ring overflow. */
    MM_BUFFERED_LOSS_SUPPRESS = 2 /* Count drops in stats only; never emit MM_LOSS_MISSED records. */
} mm_buffered_loss_mode;

typedef struct {
    uint8_t *ring_buf;             /* Optional caller-placed buffer (e.g. PSRAM). */
    size_t ring_capacity;          /* Required: >= 256 bytes (e.g. 1 MiB). */
    const mm_allocator *allocator; /* Used for struct (and ring_buf if NULL). */
    uint32_t flush_interval_ms;    /* Declared loss window in ms (0 -> 30000). */
    uint8_t high_water_percent;    /* Trigger need_flush at this % full (0 -> 50). */
    mm_buffered_loss_mode missed_loss; /* MM_LOSS_MISSED gating on ring overflow (0 -> INHERIT). */
} mm_buffered_options;

typedef struct {
    size_t ring_capacity;
    size_t ring_used;
    uint32_t flush_interval_ms;
    uint64_t appended_records;
    uint64_t flushed_records;
    uint64_t flushes;
    uint64_t ring_drops;
    uint64_t flush_errors;
    /* The producer's next seq as of its last mm_buffered_append() return; exact on that thread. */
    uint64_t producer_next_seq;
} mm_buffered_stats;

mm_journal_status mm_buffered_open(mm_buffered_journal **out, mm_journal *journal,
                                   const mm_buffered_options *options);
void mm_buffered_close(mm_buffered_journal *bj);

/* Lock-free SPSC producer append. Returns MM_JOURNAL_FULL on overflow (always
 * counting drops in mm_buffered_stats.ring_drops and setting *need_flush true;
 * emitting a binary MM_KIND_LOSS / MM_LOSS_MISSED record on subsequent space
 * recovery only when enabled by options->missed_loss and, under
 * MM_BUFFERED_LOSS_INHERIT, mm_multi_options.emit_gap_loss). Sets *need_flush
 * true when ring usage reaches high_water_percent. */
mm_journal_status mm_buffered_append(mm_buffered_journal *bj, mm_kind kind,
                                     uint64_t mono_us, uint32_t boot,
                                     const void *payload, uint32_t len,
                                     bool *need_flush);

/* Consumer flush: drains records present in the ring at entry to disk with
 * fsync. When the ring is empty (either at entry or after draining queued
 * records) and the producer is idle, materializes any pending multi-medium
 * eviction range requested by mm_journal_delivery_start() / mm_peer_batch()
 * so delivery does not stall. Contract: when delivery returns MM_JOURNAL_BUSY
 * under a buffered owner, call mm_buffered_flush() and retry once. Eviction
 * markers are narrowed once against currently readable media at reservation
 * time (idle flush) or before the first commit attempt of a staged ring
 * marker, and every retry commits byte-identical bytes (the sequence floor
 * only ever increases). If a primary remount makes every seq in a marker's
 * range readable again after the marker was already staged in the ring or
 * reserved (v1 has no zero-loss filler record), that seq is still committed as
 * reserved/staged to preserve seq continuity while the remounted records
 * remain readable and deliver normally. Consumes ring bytes strictly after
 * durable commit. Safe to call on shutdown, reboot, or periodic flush timer. */
mm_journal_status mm_buffered_flush(mm_buffered_journal *bj);

/* Coordinate a sequence-floor jump with both the underlying journal and the
 * ring producer so subsequent records start at >= floor. */
mm_journal_status mm_buffered_raise_floor(mm_buffered_journal *bj, uint64_t floor);

mm_journal *mm_buffered_journal_get(mm_buffered_journal *bj);
void mm_buffered_stats_get(const mm_buffered_journal *bj, mm_buffered_stats *out);

#ifdef __cplusplus
}
#endif
#endif
