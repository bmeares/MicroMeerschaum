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

typedef struct {
    uint8_t *ring_buf;             /* Optional caller-placed buffer (e.g. PSRAM). */
    size_t ring_capacity;          /* Required: >= 256 bytes (e.g. 1 MiB). */
    const mm_allocator *allocator; /* Used for struct (and ring_buf if NULL). */
    uint32_t flush_interval_ms;    /* Declared loss window in ms (0 -> 30000). */
    uint8_t high_water_percent;    /* Trigger need_flush at this % full (0 -> 50). */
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
} mm_buffered_stats;

mm_journal_status mm_buffered_open(mm_buffered_journal **out, mm_journal *journal,
                                   const mm_buffered_options *options);
void mm_buffered_close(mm_buffered_journal *bj);

/* Lock-free SPSC producer append. Returns MM_JOURNAL_FULL on overflow (counting
 * missed samples for subsequent MM_LOSS_MISSED emission). Sets *need_flush true
 * when ring usage reaches high_water_percent. */
mm_journal_status mm_buffered_append(mm_buffered_journal *bj, mm_kind kind,
                                     uint64_t mono_us, uint32_t boot,
                                     const void *payload, uint32_t len,
                                     bool *need_flush);

/* Consumer flush: drains records present in the ring at entry to disk with
 * fsync. Consumes ring bytes strictly after durable commit. Safe to call on
 * shutdown, reboot, or periodic flush timer. */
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
