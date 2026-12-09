// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_JOURNAL_H
#define MICROMEERSCHAUM_JOURNAL_H

#include <stdbool.h>
#include "micromeerschaum/alloc.h"
#include "micromeerschaum/protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Serialize operations on each handle. Memory includes at most one cached
 * segment (zero cached segments on multi-medium journals), one descriptor per
 * published run and one interval per distinct coverage range. */
typedef struct mm_journal mm_journal;

typedef enum {
    MM_JOURNAL_OK = 0, MM_JOURNAL_INVALID, MM_JOURNAL_IO, MM_JOURNAL_CORRUPT,
    MM_JOURNAL_CONFLICT, MM_JOURNAL_NOT_FOUND, MM_JOURNAL_TOO_SMALL,
    MM_JOURNAL_FULL, MM_JOURNAL_BUSY, MM_JOURNAL_UNCERTAIN, MM_JOURNAL_NOMEM
} mm_journal_status;
const char *mm_journal_status_name(mm_journal_status status);

typedef enum { MM_JOURNAL_ORIGIN = 1, MM_JOURNAL_RECEIVER = 2 } mm_journal_mode;

typedef struct {
    mm_stream stream;
    mm_journal_mode mode;
    mm_receipt_role role;
    uint64_t issuer;       /* Authorized receiver of this delivery. */
    uint64_t destination;  /* Final destination, including for custody. */
    uint64_t max_bytes;    /* Runtime limit on published segment bytes. Zero is unlimited. */
} mm_journal_config;

#define MM_JOURNAL_SEGMENT_MAX (1024u * 1024u)

typedef struct {
    mm_kind kind;
    uint64_t mono_us;
    uint32_t boot;
    const void *payload;
    uint32_t len;
} mm_sample;

/* create=true provisions an empty directory or reopens a matching store.
 * create=false requires a provisioned store. On ESP, this opens PIPE.MM in
 * the supplied directory (16 active 4096-byte segments, keep-old). */
mm_journal_status mm_journal_open(mm_journal **out, const char *directory,
                                  const mm_journal_config *config, bool create);
mm_journal_status mm_journal_open_alloc(mm_journal **out, const char *directory,
                                        const mm_journal_config *config,
                                        const mm_allocator *allocator, bool create);
typedef enum { MM_KEEP_OLD = 0, MM_KEEP_NEW = 1 } mm_retention;
typedef struct {
    uint16_t segments;       /* 2..64 active segments, plus a preallocated spare. */
    uint32_t segment_bytes;  /* 512..1 MiB. One group must fit one segment. */
    mm_retention retention;
} mm_volume_options;

/* A bounded journal in one preallocated file on a mounted LittleFS/FatFs
 * volume or a POSIX host. Use one canonical path and serialize ownership on
 * device. Geometry and retention are checked on reopen. */
mm_journal_status mm_journal_open_volume(mm_journal **out, const char *path,
                                         const mm_journal_config *config,
                                         const mm_volume_options *options, bool create);
mm_journal_status mm_journal_open_volume_alloc(mm_journal **out, const char *path,
                                               const mm_journal_config *config,
                                               const mm_volume_options *options,
                                               const mm_allocator *allocator, bool create);

/* Multi-medium segment-directory journal (e.g. primary SD + fallback flash).
 * Reads stream directly from segment files without a whole-segment RAM cache. */
#define MM_MULTI_MAX_MEDIA 2u
/* Strict cooperative yield bounds for multi-medium scans: between callbacks,
 * loops walk at most MM_MULTI_YIELD_RECORDS records/directory entries and read
 * at most MM_MULTI_YIELD_BYTES via fread (yielding before any refill or chunk
 * read that would cross the byte bound).
 *
 * Concurrency contract: yield_fn runs mid-operation while internal scan_buf
 * and read-cursor state are live. Do not re-enter the same mm_journal handle
 * from yield_fn, and keep any external journal mutex held across it (unlike
 * mm_send_window()'s exchange callback in sender.h, which permits unlocking). */
#define MM_MULTI_YIELD_RECORDS 64u
#define MM_MULTI_YIELD_BYTES   (16u * 1024u)

typedef bool (*mm_free_space_fn)(void *ctx, uint64_t *total_bytes, uint64_t *free_bytes);
typedef void (*mm_yield_fn)(void *ctx);

typedef struct {
    const char *dir;             /* Mounted segment directory path, or NULL if absent. */
    size_t segment_bytes;        /* 512..1 MiB target limit per .mms segment file. */
    uint8_t min_free_percent;    /* Retire oldest segments below this % free (0 = disabled). */
    bool reclaim_confirmed;      /* Delete confirmed segments on mm_journal_reclaim(). */
    bool expected;               /* True if medium slot exists even when unmounted. */
    uint64_t card_id;            /* Opaque 64-bit medium identity (e.g. mm_card_id() from CID). */
    mm_free_space_fn free_space; /* Optional free-space query callback. */
    void *ctx;
} mm_medium_config;

/* Optional persistence hooks (e.g. ESP-IDF NVS) for floor, boot, sd_bad and acked.
 * When NULL, multi-medium stores persist checksummed metadata in a file. */
typedef struct {
    bool (*get_u64)(void *ctx, const char *key, uint64_t *out);
    bool (*set_u64)(void *ctx, const char *key, uint64_t value);
    bool (*erase)(void *ctx, const char *key);
    void *ctx;
} mm_meta_store;

typedef struct {
    mm_medium_config media[MM_MULTI_MAX_MEDIA]; /* [0]=primary (SD), [1]=fallback (flash). */
    size_t medium_count;                        /* 1 or 2. */
    const mm_meta_store *meta;                  /* Optional NVS/metadata persistence hooks. */
    const mm_allocator *allocator;              /* Optional allocator (e.g. PSRAM); NULL = libc. */
    uint32_t failover_threshold;                /* Consecutive flush failures before failover (0 -> 3). */
    uint32_t skip_waits;                        /* Retries before skipping unreadable medium (0 -> 3). */
    uint64_t initial_floor;                     /* Minimum starting seq (0 -> 1). */
    bool emit_gap_loss;                         /* Emit synthesized v1 MM_LOSS_EVICTED records on
                                                 * multi-medium retire/skip gaps; also inherited by
                                                 * mm_buffered_options.missed_loss
                                                 * (MM_BUFFERED_LOSS_INHERIT) to gate MM_LOSS_MISSED
                                                 * on buffered ring overflow. */
    mm_yield_fn yield_fn;                       /* Optional cooperative yield callback during long scans.
                                                 * Must not re-enter this journal; keep external lock held. */
    void *yield_ctx;                            /* User context passed to yield_fn. */
} mm_multi_options;

typedef struct {
    size_t active_medium;     /* 0 = primary, 1 = fallback. */
    bool primary_mounted;
    bool fallback_mounted;
    bool primary_held_off;    /* True while primary card CID matches persisted bad card. */
    bool primary_ejected;
    uint32_t boot;
    uint64_t next_seq;
    uint64_t confirmed;
    uint64_t primary_through; /* Primary holds no seq past this (UINT64_MAX if active). */
    uint64_t oldest_seq;
    uint64_t segment_count;
    uint64_t segment_bytes;   /* Always 0 from O(1) mm_journal_multi_stats(); use mm_journal_multi_usage(). */
    uint64_t retired_segments;
    uint64_t write_errors;
    uint64_t skipped_seqs;
    uint32_t recovered_tail;
    uint64_t high;            /* Highest durably committed sequence number. */
    uint32_t primary_failures;/* Consecutive primary write failures toward failover_threshold. */
    bool eviction_requested;  /* A probe returned BUSY for a marker that mm_buffered_flush() commits. */
} mm_multi_stats;

typedef enum {
    MM_EJECT_NO_CARD = 0,
    MM_EJECT_NO_FALLBACK,
    MM_EJECT_UNACKED,
    MM_EJECT_EJECTED
} mm_eject_result;

typedef enum {
    MM_MOUNT_NO_SLOT = 0,
    MM_MOUNT_HOLD_OFF,
    MM_MOUNT_JOURNAL
} mm_mount_result;

/* Pack an SD card CID's manufacturer, serial and date into a non-zero 64-bit ID. */
uint64_t mm_card_id(int mfg_id, uint32_t serial, int date);

mm_journal_status mm_journal_open_multi(mm_journal **out,
                                        const mm_journal_config *config,
                                        const mm_multi_options *options);
/* Raise the persisted sequence floor for continuity with an existing server cursor.
 * Next append begins at >= floor in a fresh segment (never creating an intra-segment gap). */
mm_journal_status mm_journal_raise_floor(mm_journal *j, uint64_t floor);
/* Hot-swap helpers for primary medium (e.g. SD card). */
mm_eject_result mm_journal_eject_primary(mm_journal *j, bool force, uint64_t *unacked_out);
mm_mount_result mm_journal_mount_primary(mm_journal *j, const char *dir, uint64_t card_id,
                                         mm_free_space_fn free_space, void *free_ctx);
typedef struct {
    uint64_t segment_count;
    uint64_t segment_bytes;
    uint64_t oldest_seq;
    uint64_t newest_seq;
} mm_multi_usage;

/* Clear persisted bad-card hold-off mark; returns true if a mark was present. */
bool mm_journal_trust_primary(mm_journal *j);
/* O(1) snapshot of multi-medium journal state (zero filesystem I/O; leaves
 * segment_bytes = 0). Call mm_journal_multi_usage() for exact on-disk bytes. */
bool mm_journal_multi_stats(const mm_journal *j, mm_multi_stats *out);
/* Explicit directory + stat() scan returning exact on-disk usage for one mounted medium. */
bool mm_journal_multi_usage(const mm_journal *j, size_t medium_index, mm_multi_usage *out);

void mm_journal_close(mm_journal *j);
const mm_journal_config *mm_journal_config_get(const mm_journal *j);
const mm_allocator *mm_journal_allocator_get(const mm_journal *j);
/* A failed/uncertain commit requires reopening before reading or issuing receipts. */
bool mm_journal_needs_reopen(const mm_journal *j);
uint64_t mm_journal_prefix(const mm_journal *j);     /* Contiguous accounted-for prefix. */
uint64_t mm_journal_high(const mm_journal *j);       /* Highest allocated or received sequence. */
uint64_t mm_journal_confirmed(const mm_journal *j);  /* Sender's durable receipt position. */

/* A received sequence range, its locally authenticated sender, and the route
 * reported by that sender, oldest hop first. Enumeration order is unspecified. */
typedef struct {
    uint64_t first, last, sender;
    size_t hop_count;
    mm_hop hops[MM_BATCH_MAX_HOPS];
} mm_route_range;

size_t mm_journal_route_count(const mm_journal *j);
mm_journal_status mm_journal_route_get(const mm_journal *j, size_t index, mm_route_range *out);
/* Called after envelope validation. Record the authenticated route along with
 * the checked original records. A full route store withholds acceptance. */
mm_journal_status mm_journal_ingest_route(mm_journal *j, const uint8_t *records, size_t len,
                                          const mm_route_range *route);

/* Number of samples missed at admission awaiting a sequence-bearing loss
 * record. Reclaim automatically attempts to materialize the counter. */
uint64_t mm_journal_missed(const mm_journal *j);
mm_journal_status mm_journal_flush_loss(mm_journal *j);

/* One commit for the group. A newly attempted group returning UNCERTAIN sets
 * first_seq to its candidate identity. Reopen and reconcile before resuming.
 * When only overflow accounting was attempted, first_seq stays zero.
 * Reopen and inspect pending loss before counting those samples again. */
mm_journal_status mm_journal_append_group(mm_journal *j, const mm_sample *rows, size_t count,
                                          uint64_t *first_seq);
mm_journal_status mm_journal_append(mm_journal *j, mm_kind kind, uint64_t mono_us, uint32_t boot,
                                    const void *payload, uint32_t len, uint64_t *seq);

/* Caller validates and authorizes the enclosing stream and delivery first.
 * Input is the exact concatenated consecutive record bytes of a batch. */
mm_journal_status mm_journal_ingest(mm_journal *j, const uint8_t *records, size_t len);
/* Returns NOT_FOUND for a missing/reclaimed sequence even if its position
 * is covered by a loss declaration. TOO_SMALL sets *used to the required size. */
mm_journal_status mm_journal_read(mm_journal *j, uint64_t seq, uint8_t *out,
                                  size_t cap, size_t *used);

/* Streaming reader handle keeping one segment file open across consecutive
 * sequence reads. Caller-owned (zero heap). Do not mutate or close j while
 * a reader is open; always call mm_journal_reader_close() when finished. */
typedef struct {
    uint64_t _opaque[9]; /* Internal state (<= 72 B on 64-bit). */
} mm_journal_reader;

void mm_journal_reader_init(mm_journal_reader *r, mm_journal *j);
mm_journal_status mm_journal_reader_read(mm_journal_reader *r, uint64_t seq,
                                         uint8_t *out, size_t cap, size_t *used);
void mm_journal_reader_close(mm_journal_reader *r);
/* First retained record at or above from. NOT_FOUND when none remains. */
mm_journal_status mm_journal_next(mm_journal *j, uint64_t from, uint64_t *seq);
/* Select an original or the retained declaration accounting for a gap. */
mm_journal_status mm_journal_delivery_start(mm_journal *j, uint64_t from, uint64_t *seq);
/* Caller authenticates the issuer. Origins verify the provisioned receipt.
 * Custodians verify the final destination and release up to their local prefix. */
mm_journal_status mm_journal_confirm(mm_journal *j, const mm_receipt *receipt);
/* Accept a verified MM_CUSTODY receipt from an authenticated relay for the same
 * stream and destination, advancing the origin's confirmed cursor while direct
 * destination uploads remain configured for MM_DESTINATION. */
mm_journal_status mm_journal_confirm_custody(mm_journal *j, uint64_t authenticated_custodian,
                                             const mm_receipt *receipt);
/* Anchor an idle MM_CUSTODY receiver's confirmed floor to `through` so
 * mid-stream custody advances mm_journal_prefix() contiguously above
 * `through` and persists across reopen. Requires mode == MM_JOURNAL_RECEIVER,
 * role == MM_CUSTODY, and confirmed == high (no unconfirmed held records). */
mm_journal_status mm_journal_seed_custody(mm_journal *j, uint64_t through);
/* Remove fully confirmed origin or custody segments. Destinations retain original records. */
mm_journal_status mm_journal_reclaim(mm_journal *j);

/* Tests may substitute a barrier that calls fsync(fd) or returns an error. */
typedef int (*mm_journal_barrier)(int fd, void *context);
void mm_journal_set_barrier(mm_journal *j, mm_journal_barrier barrier, void *context);

/* Optional UTC microsecond clock for relay hop timestamps (defaults to 0). */
typedef int64_t (*mm_journal_clock)(void *context);
void mm_journal_set_clock(mm_journal *j, mm_journal_clock clock, void *context);
int64_t mm_journal_now_us(const mm_journal *j);

#ifdef __cplusplus
}
#endif
#endif
