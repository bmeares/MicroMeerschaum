// SPDX-License-Identifier: Apache-2.0
#ifndef MM_STORAGE_MULTI_H
#define MM_STORAGE_MULTI_H

#include "micromeerschaum/journal.h"

typedef struct mm_multi mm_multi;

mm_journal_status mm_multi_open(mm_multi **out, const mm_journal_config *config,
                                const mm_multi_options *options);
void mm_multi_close(mm_multi *m);
uint64_t mm_multi_prefix(const mm_multi *m);
uint64_t mm_multi_high(const mm_multi *m);
uint64_t mm_multi_confirmed(const mm_multi *m);
uint64_t mm_multi_missed(const mm_multi *m);
mm_journal_status mm_multi_append_group(mm_multi *m, const mm_sample *rows, size_t count,
                                        uint64_t *first_seq);
/* Append pre-encoded contiguous wire records directly (used by buffered ring). */
mm_journal_status mm_multi_append_encoded(mm_multi *m, const uint8_t *records, size_t len,
                                          uint64_t first_seq, uint64_t last_seq, uint32_t boot);
mm_journal_status mm_multi_read(mm_multi *m, uint64_t seq, uint8_t *out, size_t cap, size_t *used);
mm_journal_status mm_multi_reader_read(mm_multi *m, mm_journal_reader *r, uint64_t seq,
                                       uint8_t *out, size_t cap, size_t *used);
void mm_multi_reader_close(mm_multi *m, mm_journal_reader *r);
mm_journal_status mm_multi_next(mm_multi *m, uint64_t from, uint64_t *seq);
mm_journal_status mm_multi_delivery_start(mm_multi *m, uint64_t from, uint64_t *seq);
mm_journal_status mm_multi_confirm(mm_multi *m, const mm_receipt *receipt);
mm_journal_status mm_multi_confirm_custody(mm_multi *m, uint64_t authenticated_custodian,
                                           const mm_receipt *receipt);
mm_journal_status mm_multi_reclaim(mm_multi *m);
mm_journal_status mm_multi_raise_floor(mm_multi *m, uint64_t floor);
mm_eject_result mm_multi_eject_primary(mm_multi *m, bool force, uint64_t *unacked_out);
mm_mount_result mm_multi_mount_primary(mm_multi *m, const char *dir, uint64_t card_id,
                                       mm_free_space_fn free_space, void *free_ctx);
bool mm_multi_trust_primary(mm_multi *m);
void mm_multi_stats_get(const mm_multi *m, mm_multi_stats *out);
bool mm_multi_usage_get(const mm_multi *m, size_t medium_index, mm_multi_usage *out);
void mm_multi_set_barrier(mm_multi *m, mm_journal_barrier barrier, void *context);
uint64_t mm_multi_next_seq(const mm_multi *m);
uint32_t mm_multi_boot(const mm_multi *m);
size_t mm_multi_active_medium(const mm_multi *m);
bool mm_multi_emit_gap_loss(const mm_multi *m);
/* Claim or release buffered-journal ownership of seq allocation.
 * owner_slot is cleared if mm_multi_close() runs before mm_buffered_close(). */
bool mm_multi_claim_buffered(mm_multi *m, mm_multi **owner_slot);
void mm_multi_release_buffered(mm_multi *m);
bool mm_multi_peek_pending_eviction(const mm_multi *m, uint64_t last_seen_gen,
                                    uint64_t *first_out, uint64_t *last_out,
                                    uint64_t *gen_out);
bool mm_multi_get_pending_eviction(const mm_multi *m, uint64_t *first_out, uint64_t *last_out);
/* Trim leading and trailing readable seqs from [*first_io, *last_io].
 * Returns false if every seq in the range is now readable. Given the request slot's
 * range, it records the narrowed range for settling, or clears the slot on false. */
bool mm_multi_narrow_eviction(mm_multi *m, uint64_t *first_io, uint64_t *last_io);
/* True if a readable committed marker covers [first, last]; settles the request slot. */
bool mm_multi_eviction_already_marked(mm_multi *m, uint64_t first, uint64_t last);

#endif
