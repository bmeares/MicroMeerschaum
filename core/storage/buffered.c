// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/buffered.h"
#include "../src/le.h"
#include "multi.h"

#include <stdatomic.h>
#include <string.h>

/* Internal accessor implemented in core/storage/journal.c. */
mm_multi *mm_journal_multi_handle(mm_journal *j);

#define FLUSH_CHUNK_CAP 16384u
#define LOSS_FRAME (MM_RECORD_HEADER_SIZE + MM_LOSS_SIZE)

struct mm_buffered_journal {
    mm_journal *journal;
    mm_multi *multi;
    const mm_allocator *alloc;
    uint8_t *buf;
    size_t cap;
    bool owns_buf;
    uint32_t flush_interval_ms;
    uint8_t high_water_percent;
    bool emit_missed_loss;

    /* SPSC ring indices (1 byte kept free so head == tail means empty). */
    _Atomic size_t head;
    _Atomic size_t tail;

    /* Producer-side staging sequence & floor coordination. */
    uint64_t producer_next_seq;
    uint64_t evict_emitted_gen;
    uint64_t staged_evict_seq;
    uint64_t staged_evict_first;
    uint64_t staged_evict_last;
    _Atomic uint64_t committed_high;
    _Atomic uint64_t floor_wanted;
    _Atomic uint64_t producer_next_pub;
    _Atomic uint32_t producer_active;
    uint64_t reserved_evict_seq;
    uint64_t reserved_evict_first;
    uint64_t reserved_evict_last;
    uint32_t default_boot;

    _Atomic uint64_t pending_drops;
    _Atomic uint64_t appended_records;
    _Atomic uint64_t flushed_records;
    _Atomic uint64_t flushes;
    _Atomic uint64_t total_drops;
    _Atomic uint64_t flush_errors;

    uint8_t *scratch;
    size_t scratch_cap;
};

static size_t ring_used_from(size_t head, size_t tail, size_t cap)
{
    return head >= tail ? head - tail : cap - tail + head;
}

static size_t ring_free_from(size_t head, size_t tail, size_t cap)
{
    return (cap - 1u) - ring_used_from(head, tail, cap);
}

static void ring_write_at(uint8_t *buf, size_t cap, size_t pos, const uint8_t *src, size_t n)
{
    size_t first = cap - pos;
    if (first > n) first = n;
    memcpy(buf + pos, src, first);
    if (n > first) memcpy(buf, src + first, n - first);
}

static void ring_read_at(const uint8_t *buf, size_t cap, size_t pos, uint8_t *dst, size_t n)
{
    size_t first = cap - pos;
    if (first > n) first = n;
    memcpy(dst, buf + pos, first);
    if (n > first) memcpy(dst + first, buf, n - first);
}

mm_journal_status mm_buffered_open(mm_buffered_journal **out, mm_journal *journal,
                                   const mm_buffered_options *options)
{
    if (!out) return MM_JOURNAL_INVALID;
    *out = NULL;
    if (!journal || !options || options->ring_capacity < 256u) return MM_JOURNAL_INVALID;
    const mm_journal_config *cfg = mm_journal_config_get(journal);
    if (cfg->mode != MM_JOURNAL_ORIGIN) return MM_JOURNAL_INVALID;

    mm_multi *m = mm_journal_multi_handle(journal);
    bool emit_missed_loss;
    switch (options->missed_loss) {
    case MM_BUFFERED_LOSS_INHERIT:
        emit_missed_loss = m ? mm_multi_emit_gap_loss(m) : true;
        break;
    case MM_BUFFERED_LOSS_EMIT:
        emit_missed_loss = true;
        break;
    case MM_BUFFERED_LOSS_SUPPRESS:
        emit_missed_loss = false;
        break;
    default:
        return MM_JOURNAL_INVALID;
    }

    const mm_allocator *alloc = options->allocator ? options->allocator : mm_journal_allocator_get(journal);
    mm_buffered_journal *bj = mm_calloc(alloc, 1u, sizeof *bj);
    if (!bj) return MM_JOURNAL_NOMEM;
    bj->journal = journal;
    bj->alloc = alloc;
    bj->cap = options->ring_capacity;
    bj->flush_interval_ms = options->flush_interval_ms ? options->flush_interval_ms : 30000u;
    bj->high_water_percent = options->high_water_percent && options->high_water_percent <= 100u
                                 ? options->high_water_percent
                                 : 50u;
    bj->emit_missed_loss = emit_missed_loss;
    if (options->ring_buf) {
        bj->buf = options->ring_buf;
        bj->owns_buf = false;
    } else {
        bj->buf = mm_alloc(alloc, bj->cap);
        if (!bj->buf) { mm_free(alloc, bj); return MM_JOURNAL_NOMEM; }
        bj->owns_buf = true;
    }

    bj->scratch_cap = FLUSH_CHUNK_CAP;
    bj->scratch = mm_alloc(alloc, bj->scratch_cap);
    if (!bj->scratch) {
        if (bj->owns_buf) mm_free(alloc, bj->buf);
        mm_free(alloc, bj);
        return MM_JOURNAL_NOMEM;
    }

    atomic_init(&bj->head, 0u);
    atomic_init(&bj->tail, 0u);
    atomic_init(&bj->pending_drops, 0u);
    atomic_init(&bj->appended_records, 0u);
    atomic_init(&bj->flushed_records, 0u);
    atomic_init(&bj->flushes, 0u);
    atomic_init(&bj->total_drops, 0u);
    atomic_init(&bj->flush_errors, 0u);

    if (m) {
        if (!mm_multi_claim_buffered(m, &bj->multi)) {
            mm_free(alloc, bj->scratch);
            if (bj->owns_buf) mm_free(alloc, bj->buf);
            mm_free(alloc, bj);
            return MM_JOURNAL_BUSY;
        }
        bj->producer_next_seq = mm_multi_next_seq(m);
        bj->default_boot = mm_multi_boot(m);
    } else {
        bj->producer_next_seq = mm_journal_high(journal) + 1u;
        bj->default_boot = 1u;
    }
    atomic_init(&bj->committed_high, m ? mm_multi_high(m) : mm_journal_high(journal));
    atomic_init(&bj->floor_wanted, bj->producer_next_seq);
    atomic_init(&bj->producer_next_pub, bj->producer_next_seq);
    atomic_init(&bj->producer_active, 0u);

    *out = bj;
    return MM_JOURNAL_OK;
}

void mm_buffered_close(mm_buffered_journal *bj)
{
    if (!bj) return;
    if (bj->multi) mm_multi_release_buffered(bj->multi);
    const mm_allocator *alloc = bj->alloc;
    mm_free(alloc, bj->scratch);
    if (bj->owns_buf) mm_free(alloc, bj->buf);
    mm_free(alloc, bj);
}

static bool push_wire_record(mm_buffered_journal *bj, mm_kind kind, uint64_t mono_us,
                             uint32_t boot, const void *payload, uint32_t len, bool *need_flush)
{
    size_t total = MM_RECORD_HEADER_SIZE + (size_t)len;
    size_t head = atomic_load_explicit(&bj->head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&bj->tail, memory_order_acquire);
    if (total > ring_free_from(head, tail, bj->cap)) return false;

    uint64_t floor = atomic_load_explicit(&bj->floor_wanted, memory_order_acquire);
    if (floor > bj->producer_next_seq) bj->producer_next_seq = floor;

    uint8_t rh[MM_RECORD_HEADER_SIZE];
    uint32_t b = boot ? boot : bj->default_boot;
    if (mm_record_header(rh, kind, bj->producer_next_seq, mono_us, b, payload, len) != MM_OK)
        return false;

    ring_write_at(bj->buf, bj->cap, head, rh, MM_RECORD_HEADER_SIZE);
    size_t pos = (head + MM_RECORD_HEADER_SIZE) % bj->cap;
    if (len) {
        ring_write_at(bj->buf, bj->cap, pos, (const uint8_t *)payload, len);
        pos = (pos + len) % bj->cap;
    }
    bj->producer_next_seq++;
    atomic_store_explicit(&bj->head, pos, memory_order_release);
    atomic_fetch_add_explicit(&bj->appended_records, 1u, memory_order_relaxed);

    if (need_flush) {
        size_t used = ring_used_from(pos, tail, bj->cap);
        *need_flush = (used * 100u) >= (bj->cap * (size_t)bj->high_water_percent);
    }
    return true;
}

mm_journal_status mm_buffered_append(mm_buffered_journal *bj, mm_kind kind,
                                     uint64_t mono_us, uint32_t boot,
                                     const void *payload, uint32_t len,
                                     bool *need_flush)
{
    if (need_flush) *need_flush = false;
    if (!bj || (len && !payload) || len > MM_RECORD_MAX_PAYLOAD ||
        (kind != MM_KIND_DATA && kind != MM_KIND_LOSS))
        return MM_JOURNAL_INVALID;

    atomic_store_explicit(&bj->producer_active, 1u, memory_order_seq_cst);
    uint64_t init_floor = atomic_load_explicit(&bj->floor_wanted, memory_order_seq_cst);
    if (init_floor > bj->producer_next_seq) bj->producer_next_seq = init_floor;

    /* Materialize any pending multi-medium eviction range before this record
     * so the buffered producer stays the sole sequence allocator. */
    mm_multi *m = bj->multi;
    if (m) {
        uint64_t ev_first = 0u, ev_last = 0u, ev_gen = 0u;
        if (mm_multi_peek_pending_eviction(m, bj->evict_emitted_gen,
                                           &ev_first, &ev_last, &ev_gen)) {
            uint64_t committed = atomic_load_explicit(&bj->committed_high, memory_order_acquire);
            if (bj->staged_evict_seq > committed &&
                bj->staged_evict_first == ev_first && bj->staged_evict_last == ev_last) {
                bj->evict_emitted_gen = ev_gen;
            } else {
                uint64_t floor = atomic_load_explicit(&bj->floor_wanted, memory_order_acquire);
                uint64_t cand_seq = floor > bj->producer_next_seq ? floor : bj->producer_next_seq;
                uint8_t loss_payload[MM_LOSS_SIZE];
                mm_loss loss = {MM_LOSS_EVICTED, ev_first, ev_last};
                if (mm_loss_encode(loss_payload, &loss, cand_seq) == MM_OK &&
                    push_wire_record(bj, MM_KIND_LOSS, mono_us, boot,
                                     loss_payload, MM_LOSS_SIZE, need_flush)) {
                    bj->evict_emitted_gen = ev_gen;
                    bj->staged_evict_seq = bj->producer_next_seq - 1u;
                    bj->staged_evict_first = ev_first;
                    bj->staged_evict_last = ev_last;
                }
            }
        }
    }

    /* If earlier samples were dropped on ring overflow, materialize MM_LOSS_MISSED
     * before this new observation as soon as ring space permits (when enabled). */
    if (bj->emit_missed_loss) {
        uint64_t drops = atomic_load_explicit(&bj->pending_drops, memory_order_relaxed);
        if (drops > 0u) {
            uint64_t floor = atomic_load_explicit(&bj->floor_wanted, memory_order_acquire);
            uint64_t cand_seq = floor > bj->producer_next_seq ? floor : bj->producer_next_seq;
            uint8_t loss_payload[MM_LOSS_SIZE];
            mm_loss loss = {MM_LOSS_MISSED, drops, 0u};
            if (mm_loss_encode(loss_payload, &loss, cand_seq) == MM_OK &&
                push_wire_record(bj, MM_KIND_LOSS, mono_us, boot, loss_payload, MM_LOSS_SIZE, need_flush)) {
                atomic_store_explicit(&bj->pending_drops, 0u, memory_order_relaxed);
            }
        }
    }

    mm_journal_status ret = MM_JOURNAL_OK;
    if (!push_wire_record(bj, kind, mono_us, boot, payload, len, need_flush)) {
        if (kind == MM_KIND_DATA) {
            if (bj->emit_missed_loss)
                atomic_fetch_add_explicit(&bj->pending_drops, 1u, memory_order_relaxed);
            atomic_fetch_add_explicit(&bj->total_drops, 1u, memory_order_relaxed);
        }
        if (need_flush) *need_flush = true;
        ret = MM_JOURNAL_FULL;
    }
    atomic_store_explicit(&bj->producer_next_pub, bj->producer_next_seq, memory_order_release);
    atomic_store_explicit(&bj->producer_active, 0u, memory_order_seq_cst);
    return ret;
}

static mm_journal_status ensure_scratch(mm_buffered_journal *bj, size_t need)
{
    if (need <= bj->scratch_cap) return MM_JOURNAL_OK;
    uint8_t *p = mm_realloc(bj->alloc, bj->scratch, need);
    if (!p) return MM_JOURNAL_NOMEM;
    bj->scratch = p;
    bj->scratch_cap = need;
    return MM_JOURNAL_OK;
}

static mm_journal_status commit_eviction_at_seq(mm_buffered_journal *bj, mm_multi *m,
                                                uint64_t seq, uint64_t ev_first, uint64_t ev_last)
{
    uint8_t frame[LOSS_FRAME];
    mm_loss loss = {MM_LOSS_EVICTED, ev_first, ev_last};
    if (mm_loss_encode(frame + MM_RECORD_HEADER_SIZE, &loss, seq) != MM_OK)
        return MM_JOURNAL_INVALID;
    uint32_t boot = mm_multi_boot(m);
    if (mm_record_header(frame, MM_KIND_LOSS, seq, 0u, boot,
                         frame + MM_RECORD_HEADER_SIZE, MM_LOSS_SIZE) != MM_OK)
        return MM_JOURNAL_INVALID;

    size_t active_before = mm_multi_active_medium(m);
    mm_journal_status st = mm_multi_append_encoded(m, frame, sizeof frame, seq, seq, boot);
    if (st != MM_JOURNAL_OK) {
        atomic_fetch_add_explicit(&bj->flush_errors, 1u, memory_order_relaxed);
        if (mm_multi_active_medium(m) != active_before) {
            st = mm_multi_append_encoded(m, frame, sizeof frame, seq, seq, boot);
        }
        if (st != MM_JOURNAL_OK) return st;
    }
    atomic_store_explicit(&bj->committed_high, seq, memory_order_release);
    atomic_fetch_add_explicit(&bj->flushed_records, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&bj->flushes, 1u, memory_order_relaxed);
    return MM_JOURNAL_OK;
}

static bool try_cancel_reserved_eviction(mm_buffered_journal *bj)
{
    uint64_t cand = bj->reserved_evict_seq;
    if (!cand) return true;
    if (atomic_load_explicit(&bj->producer_active, memory_order_seq_cst) != 0u)
        return false;
    size_t tail = atomic_load_explicit(&bj->tail, memory_order_relaxed);
    if (atomic_load_explicit(&bj->head, memory_order_acquire) != tail)
        return false;
    if (atomic_load_explicit(&bj->producer_next_pub, memory_order_acquire) != cand)
        return false;

    uint64_t expected = cand + 1u;
    if (!atomic_compare_exchange_strong_explicit(&bj->floor_wanted, &expected, cand,
                                                 memory_order_seq_cst,
                                                 memory_order_seq_cst)) {
        return false;
    }
    if (atomic_load_explicit(&bj->producer_active, memory_order_seq_cst) != 0u ||
        atomic_load_explicit(&bj->head, memory_order_acquire) != tail ||
        atomic_load_explicit(&bj->producer_next_pub, memory_order_acquire) != cand) {
        uint64_t cur = atomic_load_explicit(&bj->floor_wanted, memory_order_seq_cst);
        while (cand + 1u > cur &&
               !atomic_compare_exchange_weak_explicit(&bj->floor_wanted, &cur, cand + 1u,
                                                      memory_order_seq_cst,
                                                      memory_order_seq_cst)) {
        }
        return false;
    }
    bj->reserved_evict_seq = 0u;
    return true;
}

static void narrow_staged_evictions(mm_multi *m, uint8_t *buf, size_t len)
{
    size_t off = 0u;
    while (off + MM_RECORD_HEADER_SIZE <= len) {
        uint8_t *rh = buf + off;
        uint32_t plen = mm_get32(rh + 4);
        size_t total = MM_RECORD_HEADER_SIZE + (size_t)plen;
        if (total > len - off) break;
        if (rh[3] == MM_KIND_LOSS && plen == MM_LOSS_SIZE) {
            uint64_t seq = mm_get64(rh + 8);
            uint64_t mono_us = mm_get64(rh + 16);
            uint32_t boot = mm_get32(rh + 24);
            mm_loss loss;
            if (mm_loss_decode(rh + MM_RECORD_HEADER_SIZE, plen, seq, &loss) == MM_OK &&
                loss.kind == MM_LOSS_EVICTED) {
                uint64_t nf = loss.first, nl = loss.last;
                if (mm_multi_narrow_eviction(m, &nf, &nl) &&
                    (nf != loss.first || nl != loss.last)) {
                    mm_loss narrowed = {MM_LOSS_EVICTED, nf, nl};
                    uint8_t lp[MM_LOSS_SIZE];
                    uint8_t nh[MM_RECORD_HEADER_SIZE];
                    if (mm_loss_encode(lp, &narrowed, seq) == MM_OK &&
                        mm_record_header(nh, MM_KIND_LOSS, seq, mono_us, boot,
                                         lp, MM_LOSS_SIZE) == MM_OK) {
                        memcpy(rh, nh, MM_RECORD_HEADER_SIZE);
                        memcpy(rh + MM_RECORD_HEADER_SIZE, lp, MM_LOSS_SIZE);
                    }
                }
            }
        }
        off += total;
    }
}

static mm_journal_status commit_reserved_eviction(mm_buffered_journal *bj, mm_multi *m)
{
    uint64_t seq = bj->reserved_evict_seq;
    if (seq == 0u) return MM_JOURNAL_OK;
    if (seq <= mm_multi_high(m)) {
        bj->reserved_evict_seq = 0u;
        return MM_JOURNAL_OK;
    }
    uint64_t ev_first = bj->reserved_evict_first;
    uint64_t ev_last = bj->reserved_evict_last;
    if (mm_multi_narrow_eviction(m, &ev_first, &ev_last)) {
        bj->reserved_evict_first = ev_first;
        bj->reserved_evict_last = ev_last;
    } else if (try_cancel_reserved_eviction(bj)) {
        return MM_JOURNAL_OK;
    }
    mm_journal_status st = commit_eviction_at_seq(bj, m, seq, ev_first, ev_last);
    if (st == MM_JOURNAL_OK) bj->reserved_evict_seq = 0u;
    return st;
}

static mm_journal_status commit_reserved_if_idle(mm_buffered_journal *bj, mm_multi *m)
{
    if (bj->reserved_evict_seq == 0u) return MM_JOURNAL_OK;
    /* Never spin on an active producer; return and resolve on the next flush. */
    if (atomic_load_explicit(&bj->producer_active, memory_order_seq_cst) != 0u)
        return MM_JOURNAL_OK;
    size_t tail = atomic_load_explicit(&bj->tail, memory_order_relaxed);
    if (atomic_load_explicit(&bj->head, memory_order_acquire) != tail)
        return MM_JOURNAL_OK;
    return commit_reserved_eviction(bj, m);
}

static mm_journal_status claim_idle_eviction(mm_buffered_journal *bj, mm_multi *m)
{
    if (bj->reserved_evict_seq != 0u) return commit_reserved_if_idle(bj, m);
    uint64_t ev_first = 0u, ev_last = 0u;
    if (!mm_multi_get_pending_eviction(m, &ev_first, &ev_last)) return MM_JOURNAL_OK;
    if (!mm_multi_narrow_eviction(m, &ev_first, &ev_last)) return MM_JOURNAL_OK;

    if (atomic_load_explicit(&bj->producer_active, memory_order_seq_cst) != 0u)
        return MM_JOURNAL_OK;
    size_t tail = atomic_load_explicit(&bj->tail, memory_order_relaxed);
    if (atomic_load_explicit(&bj->head, memory_order_acquire) != tail)
        return MM_JOURNAL_OK;

    uint64_t cand = atomic_load_explicit(&bj->producer_next_pub, memory_order_acquire);
    /* Re-check empty after loading producer_next_pub to avoid raising floor over a staged push. */
    if (atomic_load_explicit(&bj->head, memory_order_acquire) != tail)
        return MM_JOURNAL_OK;
    uint64_t floor = atomic_load_explicit(&bj->floor_wanted, memory_order_acquire);
    if (floor > cand) cand = floor;
    uint64_t high = mm_multi_high(m);
    if (high == UINT64_MAX) return MM_JOURNAL_FULL;
    if (cand <= high) cand = high + 1u;
    if (cand <= ev_last) cand = ev_last + 1u;
    if (cand == UINT64_MAX) return MM_JOURNAL_FULL;

    /* Reserve cand by raising floor_wanted to cand + 1, and keep cand reserved so it is
     * always committed (or satisfied by a concurrent producer push at cand), never leaked. */
    uint64_t cur = atomic_load_explicit(&bj->floor_wanted, memory_order_seq_cst);
    while (cand + 1u > cur &&
           !atomic_compare_exchange_weak_explicit(&bj->floor_wanted, &cur, cand + 1u,
                                                  memory_order_seq_cst,
                                                  memory_order_seq_cst)) {
    }
    bj->reserved_evict_seq = cand;
    bj->reserved_evict_first = ev_first;
    bj->reserved_evict_last = ev_last;

    return commit_reserved_if_idle(bj, m);
}

mm_journal_status mm_buffered_flush(mm_buffered_journal *bj)
{
    if (!bj) return MM_JOURNAL_INVALID;
    mm_multi *m = bj->multi;
    size_t head = atomic_load_explicit(&bj->head, memory_order_acquire);
    size_t tail = atomic_load_explicit(&bj->tail, memory_order_relaxed);
    size_t budget = ring_used_from(head, tail, bj->cap);
    if (!budget) {
        if (!m) return MM_JOURNAL_OK;
        mm_journal_status ist = claim_idle_eviction(bj, m);
        if (ist != MM_JOURNAL_OK) return ist;
        /* Re-check if producer staged records concurrently while claiming cand. */
        head = atomic_load_explicit(&bj->head, memory_order_acquire);
        budget = ring_used_from(head, tail, bj->cap);
        if (!budget) return MM_JOURNAL_OK;
    }

    while (budget > 0u) {
        uint8_t rh[MM_RECORD_HEADER_SIZE];
        ring_read_at(bj->buf, bj->cap, tail, rh, MM_RECORD_HEADER_SIZE);
        uint32_t plen = mm_get32(rh + 4);
        uint64_t first_seq = mm_get64(rh + 8);
        uint32_t first_boot = mm_get32(rh + 24);
        size_t first_len = MM_RECORD_HEADER_SIZE + (size_t)plen;
        if (first_len > budget) return MM_JOURNAL_CORRUPT;

        if (m) {
            /* Resolve any reserved idle eviction before draining past its seq. */
            if (bj->reserved_evict_seq != 0u && first_seq > bj->reserved_evict_seq) {
                mm_journal_status rst = commit_reserved_eviction(bj, m);
                if (rst != MM_JOURNAL_OK) return rst;
            }
            /* Gather contiguous-sequence records up to chunk size (or one large record). */
            size_t run_bytes = first_len;
            uint64_t last_seq = first_seq;
            uint64_t run_count = 1u;
            size_t scan = (tail + first_len) % bj->cap;
            while (run_bytes < budget) {
                uint8_t nh[MM_RECORD_HEADER_SIZE];
                ring_read_at(bj->buf, bj->cap, scan, nh, MM_RECORD_HEADER_SIZE);
                uint32_t nplen = mm_get32(nh + 4);
                uint64_t nseq = mm_get64(nh + 8);
                size_t nlen = MM_RECORD_HEADER_SIZE + (size_t)nplen;
                if (nseq != last_seq + 1u) break;
                if (run_bytes + nlen > bj->scratch_cap) break;
                run_bytes += nlen;
                last_seq = nseq;
                run_count++;
                scan = (scan + nlen) % bj->cap;
            }
            mm_journal_status st = ensure_scratch(bj, run_bytes);
            if (st != MM_JOURNAL_OK) return st;
            ring_read_at(bj->buf, bj->cap, tail, bj->scratch, run_bytes);
            narrow_staged_evictions(m, bj->scratch, run_bytes);

            size_t active_before = mm_multi_active_medium(m);
            st = mm_multi_append_encoded(m, bj->scratch, run_bytes, first_seq, last_seq, first_boot);
            if (st != MM_JOURNAL_OK) {
                atomic_fetch_add_explicit(&bj->flush_errors, 1u, memory_order_relaxed);
                /* If the 3rd failure triggered failover to fallback, retry the exact
                 * same unconsumed ring bytes immediately onto fallback! */
                if (mm_multi_active_medium(m) != active_before) {
                    st = mm_multi_append_encoded(m, bj->scratch, run_bytes, first_seq, last_seq, first_boot);
                }
                if (st != MM_JOURNAL_OK) return st;
            }
            if (bj->reserved_evict_seq != 0u &&
                first_seq <= bj->reserved_evict_seq && bj->reserved_evict_seq <= last_seq) {
                bj->reserved_evict_seq = 0u;
            }
            atomic_store_explicit(&bj->committed_high, last_seq, memory_order_release);
            /* Consume strictly AFTER durable fsync commit succeeded. */
            tail = (tail + run_bytes) % bj->cap;
            atomic_store_explicit(&bj->tail, tail, memory_order_release);
            budget -= run_bytes;
            atomic_fetch_add_explicit(&bj->flushed_records, run_count, memory_order_relaxed);
            atomic_fetch_add_explicit(&bj->flushes, 1u, memory_order_relaxed);
        } else {
            /* Single-medium volume/directory journal fallback. */
            mm_journal_status st = ensure_scratch(bj, first_len);
            if (st != MM_JOURNAL_OK) return st;
            ring_read_at(bj->buf, bj->cap, tail, bj->scratch, first_len);
            mm_record rec;
            size_t consumed = 0;
            if (mm_record_decode(bj->scratch, first_len, &rec, &consumed) != MM_OK)
                return MM_JOURNAL_CORRUPT;
            uint64_t seq = 0;
            st = mm_journal_append(bj->journal, rec.kind, rec.mono_us, rec.boot,
                                   rec.payload, rec.len, &seq);
            if (st != MM_JOURNAL_OK) {
                atomic_fetch_add_explicit(&bj->flush_errors, 1u, memory_order_relaxed);
                return st;
            }
            tail = (tail + first_len) % bj->cap;
            atomic_store_explicit(&bj->tail, tail, memory_order_release);
            budget -= first_len;
            atomic_store_explicit(&bj->committed_high, seq, memory_order_release);
            atomic_fetch_add_explicit(&bj->flushed_records, 1u, memory_order_relaxed);
            atomic_fetch_add_explicit(&bj->flushes, 1u, memory_order_relaxed);
        }
    }
    if (m) {
        mm_journal_status ist = claim_idle_eviction(bj, m);
        if (ist != MM_JOURNAL_OK) return ist;
    }
    return MM_JOURNAL_OK;
}

mm_journal_status mm_buffered_raise_floor(mm_buffered_journal *bj, uint64_t floor)
{
    if (!bj || !floor) return MM_JOURNAL_INVALID;
    uint64_t cur = atomic_load_explicit(&bj->floor_wanted, memory_order_acquire);
    while (floor > cur &&
           !atomic_compare_exchange_weak_explicit(&bj->floor_wanted, &cur, floor,
                                                  memory_order_release, memory_order_acquire)) {
    }
    if (mm_journal_multi_handle(bj->journal))
        return mm_journal_raise_floor(bj->journal, floor);
    return MM_JOURNAL_OK;
}

mm_journal *mm_buffered_journal_get(mm_buffered_journal *bj)
{
    return bj ? bj->journal : NULL;
}

void mm_buffered_stats_get(const mm_buffered_journal *bj, mm_buffered_stats *out)
{
    if (!bj || !out) return;
    size_t head = atomic_load_explicit(&bj->head, memory_order_acquire);
    size_t tail = atomic_load_explicit(&bj->tail, memory_order_acquire);
    *out = (mm_buffered_stats){
        .ring_capacity = bj->cap,
        .ring_used = ring_used_from(head, tail, bj->cap),
        .flush_interval_ms = bj->flush_interval_ms,
        .appended_records = atomic_load_explicit(&bj->appended_records, memory_order_relaxed),
        .flushed_records = atomic_load_explicit(&bj->flushed_records, memory_order_relaxed),
        .flushes = atomic_load_explicit(&bj->flushes, memory_order_relaxed),
        .ring_drops = atomic_load_explicit(&bj->total_drops, memory_order_relaxed),
        .flush_errors = atomic_load_explicit(&bj->flush_errors, memory_order_relaxed),
    };
}
