// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "multi.h"
#include "../src/le.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MULTI_PATH_MAX 320u
#define MULTI_SCAN_BUF_SIZE 4096u
#define MM_MULTI_OLDEST_CACHE 16u
#define META_FILE "mm_multi.meta"
#define META_TMP  "mm_multi.meta.tmp"
#define META_SIZE 44u
#define LOSS_FRAME (MM_RECORD_HEADER_SIZE + MM_LOSS_SIZE)
#define MM_MULTI_EVICT_CAP 8u

_Static_assert(MULTI_SCAN_BUF_SIZE >= MM_SEGMENT_HEADER_MAX,
               "MULTI_SCAN_BUF_SIZE too small for segment header");

typedef struct {
    uint64_t segment_first;
    uint64_t next_segment_first;
    long offset;
    uint64_t passed_seq;
} read_cursor;

typedef struct {
    mm_journal *j;
    FILE *file;
    size_t medium_idx;
    uint64_t seg_first;
    uint64_t next_seg_first;
    uint64_t passed_seq;
    long file_pos;
    uint32_t epoch;
} reader_impl;

_Static_assert(sizeof(reader_impl) <= sizeof(mm_journal_reader),
               "mm_journal_reader storage too small for reader_impl");
_Static_assert(_Alignof(reader_impl) <= _Alignof(mm_journal_reader),
               "mm_journal_reader alignment too weak for reader_impl");
_Static_assert(offsetof(reader_impl, j) == 0u,
               "reader_impl must start with mm_journal pointer");

typedef struct {
    mm_yield_fn fn;
    void *ctx;
    uint32_t items;
    size_t bytes;
} yield_state;

typedef struct {
    char *dir;
    size_t segment_bytes;
    uint8_t min_free_percent;
    bool reclaim_confirmed;
    bool expected;
    bool mounted;
    uint64_t card_id;
    mm_free_space_fn free_space;
    void *ctx;
    read_cursor cursor;
    uint64_t segment_count;
    uint64_t newest_seq;
    uint64_t oldest_seqs[MM_MULTI_OLDEST_CACHE];
    size_t oldest_count;
    bool oldest_complete;
} medium_state;

typedef struct {
    uint64_t first;
    uint64_t last;
} evict_range;

typedef struct {
    uint64_t seq;
    uint64_t first;
    uint64_t last;
} evict_record;

struct mm_multi {
    mm_journal_config config;
    char key[MM_KEY_MAX];
    const mm_allocator *alloc;
    medium_state media[MM_MULTI_MAX_MEDIA];
    size_t medium_count;
    size_t active;
    size_t last_read_medium;

    const mm_meta_store *meta;
    char *meta_dir;
    uint64_t local_floor, local_boot, local_sd_bad, local_acked;

    uint32_t failover_threshold;
    uint32_t skip_waits;
    bool emit_gap_loss;

    bool primary_held_off;
    bool primary_ejected;
    uint32_t primary_failures;
    uint64_t primary_through;

    FILE *seg_file;
    uint64_t seg_first;
    size_t seg_size;
    uint64_t seg_next;

    uint32_t boot;
    uint64_t next_seq;
    uint64_t floor_wanted;
    uint64_t high;
    uint64_t confirmed;
    uint64_t retired_segments;
    uint64_t write_errors;
    uint64_t skipped_seqs;
    uint32_t recovered_tail;

    uint64_t skip_waiting_from;
    uint32_t skip_wait_count;

    evict_record committed_evicts[MM_MULTI_EVICT_CAP];
    size_t committed_evict_count;
    evict_range pending_evicts[MM_MULTI_EVICT_CAP];
    size_t pending_evict_count;

    mm_multi **buffered_owner_slot;
    _Atomic uint64_t pending_evict_gen;
    _Atomic uint64_t pending_evict_pub_first;
    _Atomic uint64_t pending_evict_pub_last;

    uint32_t cursor_epoch;

    mm_journal_barrier barrier;
    void *barrier_ctx;

    yield_state yield;
    uint8_t scan_buf[MULTI_SCAN_BUF_SIZE];
};

static void yield_fire(yield_state *y)
{
    y->items = 0u;
    y->bytes = 0u;
    y->fn(y->ctx);
}

static void yield_account(yield_state *y, uint32_t items, size_t bytes)
{
    if (!y->fn) return;
    y->items += items;
    y->bytes += bytes;
    if (y->items >= MM_MULTI_YIELD_RECORDS || y->bytes >= MM_MULTI_YIELD_BYTES)
        yield_fire(y);
}

static void yield_before_read(yield_state *y, size_t want_bytes)
{
    if (!y->fn) return;
    if (y->bytes > 0u && want_bytes > MM_MULTI_YIELD_BYTES - y->bytes)
        yield_fire(y);
}

static void multi_yield(mm_multi *m, uint32_t items, size_t bytes)
{
    if (m) yield_account(&m->yield, items, bytes);
}

static void multi_yield_before_read(mm_multi *m, size_t want_bytes)
{
    if (m) yield_before_read(&m->yield, want_bytes);
}

uint64_t mm_card_id(int mfg_id, uint32_t serial, int date)
{
    return (UINT64_C(1) << 63) |
           ((uint64_t)(mfg_id & 0xFF) << 44) |
           ((uint64_t)(date & 0xFFF) << 32) |
           (uint64_t)serial;
}

static bool parse_seg_name(const char *name, uint64_t *first_seq)
{
    if (!name || strlen(name) != 20u || strcmp(name + 16, ".mms") != 0) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < 16u; i++) {
        char c = name[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else return false;
        v = (v << 4) | d;
    }
    if (!v) return false;
    *first_seq = v;
    return true;
}

static bool format_seg_path(char out[MULTI_PATH_MAX], const char *dir, uint64_t first_seq)
{
    int n = snprintf(out, MULTI_PATH_MAX, "%s/%016" PRIx64 ".mms", dir, first_seq);
    return n > 0 && (size_t)n < MULTI_PATH_MAX;
}

static int sync_fd(mm_multi *m, int fd)
{
    int rc;
    do {
        rc = m->barrier ? m->barrier(fd, m->barrier_ctx) : fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static void forget_cursors(mm_multi *m)
{
    m->cursor_epoch++;
    for (size_t i = 0; i < m->medium_count; i++) {
        m->media[i].cursor = (read_cursor){0};
    }
}

static void close_open_segment(mm_multi *m)
{
    if (m->seg_file) {
        fclose(m->seg_file);
        m->seg_file = NULL;
    }
    m->seg_first = 0;
    m->seg_size = 0;
    m->seg_next = 0;
}

static bool load_local_meta(mm_multi *m)
{
    if (!m->meta_dir) return false;
    char path[MULTI_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", m->meta_dir, META_FILE);
    if (n <= 0 || (size_t)n >= sizeof path) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[META_SIZE];
    bool ok = fread(buf, 1u, sizeof buf, f) == sizeof buf &&
              memcmp(buf, "MMMT\x01\0\0\0", 8u) == 0 &&
              mm_get32(buf + 40) == mm_crc32(0u, buf, 40u);
    fclose(f);
    if (!ok) return false;
    m->local_floor = mm_get64(buf + 8);
    m->local_boot = mm_get64(buf + 16);
    m->local_sd_bad = mm_get64(buf + 24);
    m->local_acked = mm_get64(buf + 32);
    return true;
}

static bool save_local_meta(mm_multi *m)
{
    if (!m->meta_dir) return false;
    char tmp[MULTI_PATH_MAX], dst[MULTI_PATH_MAX];
    int a = snprintf(tmp, sizeof tmp, "%s/%s", m->meta_dir, META_TMP);
    int b = snprintf(dst, sizeof dst, "%s/%s", m->meta_dir, META_FILE);
    if (a <= 0 || (size_t)a >= sizeof tmp || b <= 0 || (size_t)b >= sizeof dst) return false;
    uint8_t buf[META_SIZE] = {'M','M','M','T',1,0,0,0};
    mm_put64(buf + 8, m->local_floor);
    mm_put64(buf + 16, m->local_boot);
    mm_put64(buf + 24, m->local_sd_bad);
    mm_put64(buf + 32, m->local_acked);
    mm_put32(buf + 40, mm_crc32(0u, buf, 40u));
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(buf, 1u, sizeof buf, f) == sizeof buf && fflush(f) == 0 &&
              fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    if (ok && rename(tmp, dst) != 0) ok = false;
    return ok;
}

static uint64_t meta_get(mm_multi *m, const char *key, uint64_t fallback)
{
    uint64_t v = fallback;
    if (m->meta && m->meta->get_u64) {
        if (m->meta->get_u64(m->meta->ctx, key, &v)) return v;
        return fallback;
    }
    if (!strcmp(key, "floor")) return m->local_floor ? m->local_floor : fallback;
    if (!strcmp(key, "boot")) return m->local_boot ? m->local_boot : fallback;
    if (!strcmp(key, "sd_bad")) return m->local_sd_bad;
    if (!strcmp(key, "acked")) return m->local_acked;
    return fallback;
}

static bool meta_set(mm_multi *m, const char *key, uint64_t value)
{
    if (m->meta && m->meta->set_u64)
        return m->meta->set_u64(m->meta->ctx, key, value);
    if (!strcmp(key, "floor")) m->local_floor = value;
    else if (!strcmp(key, "boot")) m->local_boot = value;
    else if (!strcmp(key, "sd_bad")) m->local_sd_bad = value;
    else if (!strcmp(key, "acked")) m->local_acked = value;
    return save_local_meta(m);
}

static bool meta_erase(mm_multi *m, const char *key)
{
    if (m->meta && m->meta->erase)
        return m->meta->erase(m->meta->ctx, key);
    bool had = false;
    if (!strcmp(key, "sd_bad")) { had = m->local_sd_bad != 0; m->local_sd_bad = 0; }
    else if (!strcmp(key, "floor")) { had = m->local_floor != 0; m->local_floor = 0; }
    else if (!strcmp(key, "boot")) { had = m->local_boot != 0; m->local_boot = 0; }
    else if (!strcmp(key, "acked")) { had = m->local_acked != 0; m->local_acked = 0; }
    save_local_meta(m);
    return had;
}

static void publish_pending_eviction(mm_multi *m)
{
    uint64_t first = m->pending_evict_count > 0u ? m->pending_evicts[0].first : 0u;
    uint64_t last = m->pending_evict_count > 0u ? m->pending_evicts[0].last : 0u;
    uint64_t g = atomic_load_explicit(&m->pending_evict_gen, memory_order_relaxed);
    atomic_store_explicit(&m->pending_evict_gen, g + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&m->pending_evict_pub_first, first, memory_order_relaxed);
    atomic_store_explicit(&m->pending_evict_pub_last, last, memory_order_relaxed);
    atomic_store_explicit(&m->pending_evict_gen, g + 2u, memory_order_release);
}

static void remember_committed_eviction(mm_multi *m, uint64_t seq, uint64_t first, uint64_t last)
{
    if (!seq || !first || last < first || last <= m->confirmed) return;
    size_t out = 0u;
    for (size_t i = 0u; i < m->committed_evict_count; i++) {
        evict_record e = m->committed_evicts[i];
        if (e.last <= m->confirmed) continue;
        if (first <= e.first && e.last <= last && seq >= e.seq) continue;
        if (e.seq == seq && e.first == first && e.last == last) continue;
        m->committed_evicts[out++] = e;
    }
    m->committed_evict_count = out;
    if (m->committed_evict_count == MM_MULTI_EVICT_CAP) {
        memmove(m->committed_evicts, m->committed_evicts + 1u,
                (MM_MULTI_EVICT_CAP - 1u) * sizeof(m->committed_evicts[0]));
        m->committed_evict_count--;
    }
    m->committed_evicts[m->committed_evict_count++] = (evict_record){seq, first, last};
}

static bool find_committed_eviction(const mm_multi *m, uint64_t gap_first, uint64_t *seq_out)
{
    uint64_t best_seq = 0u;
    for (size_t i = 0u; i < m->committed_evict_count; i++) {
        evict_record e = m->committed_evicts[i];
        if (e.first <= gap_first && gap_first <= e.last && e.seq > best_seq)
            best_seq = e.seq;
    }
    if (!best_seq) return false;
    if (seq_out) *seq_out = best_seq;
    return true;
}

static bool committed_eviction_covers_range(const mm_multi *m, uint64_t first, uint64_t last)
{
    for (size_t i = 0u; i < m->committed_evict_count; i++) {
        evict_record e = m->committed_evicts[i];
        if (e.first <= first && last <= e.last) return true;
    }
    return false;
}

static void invalidate_committed_evictions_in(mm_multi *m, uint64_t first, uint64_t last)
{
    size_t out = 0u;
    for (size_t i = 0u; i < m->committed_evict_count; i++) {
        evict_record e = m->committed_evicts[i];
        if (first <= e.seq && e.seq <= last) continue;
        m->committed_evicts[out++] = e;
    }
    m->committed_evict_count = out;
}

/* Record a pending eviction range, merging ONLY overlapping or adjacent ranges so
 * retained unconfirmed records on another medium are never merged across. */
static bool add_pending_eviction(mm_multi *m, uint64_t first, uint64_t last)
{
    if (!m->emit_gap_loss) return false;
    if (first <= m->confirmed) first = m->confirmed + 1u;
    if (!first || last < first) return false;
    invalidate_committed_evictions_in(m, first, last);

    uint64_t old_head_first = m->pending_evict_count > 0u ? m->pending_evicts[0].first : 0u;
    uint64_t old_head_last = m->pending_evict_count > 0u ? m->pending_evicts[0].last : 0u;

    size_t pos = 0u;
    while (pos < m->pending_evict_count &&
           m->pending_evicts[pos].last < UINT64_MAX &&
           m->pending_evicts[pos].last + 1u < first) {
        pos++;
    }

    size_t merge_end = pos;
    uint64_t mf = first;
    uint64_t ml = last;
    while (merge_end < m->pending_evict_count &&
           (ml == UINT64_MAX || m->pending_evicts[merge_end].first <= ml + 1u)) {
        if (m->pending_evicts[merge_end].first < mf) mf = m->pending_evicts[merge_end].first;
        if (m->pending_evicts[merge_end].last > ml) ml = m->pending_evicts[merge_end].last;
        merge_end++;
    }

    if (merge_end == pos + 1u &&
        m->pending_evicts[pos].first == mf &&
        m->pending_evicts[pos].last == ml) {
        return false;
    }

    if (merge_end > pos) {
        m->pending_evicts[pos] = (evict_range){mf, ml};
        size_t removed = merge_end - pos - 1u;
        if (removed > 0u) {
            memmove(m->pending_evicts + pos + 1u, m->pending_evicts + merge_end,
                    (m->pending_evict_count - merge_end) * sizeof(m->pending_evicts[0]));
            m->pending_evict_count -= removed;
        }
    } else if (m->pending_evict_count < MM_MULTI_EVICT_CAP) {
        if (pos < m->pending_evict_count) {
            memmove(m->pending_evicts + pos + 1u, m->pending_evicts + pos,
                    (m->pending_evict_count - pos) * sizeof(m->pending_evicts[0]));
        }
        m->pending_evicts[pos] = (evict_range){mf, ml};
        m->pending_evict_count++;
    } else if (pos < MM_MULTI_EVICT_CAP) {
        /* Queue full: keep lowest-seq ranges; probe_next re-derives higher gaps later. */
        memmove(m->pending_evicts + pos + 1u, m->pending_evicts + pos,
                (MM_MULTI_EVICT_CAP - 1u - pos) * sizeof(m->pending_evicts[0]));
        m->pending_evicts[pos] = (evict_range){mf, ml};
    } else {
        return false;
    }

    if (m->pending_evicts[0].first != old_head_first ||
        m->pending_evicts[0].last != old_head_last) {
        publish_pending_eviction(m);
    }
    return true;
}

static void clear_covered_pending_evictions(mm_multi *m, uint64_t ev_first, uint64_t ev_last)
{
    if (m->pending_evict_count == 0u) return;
    uint64_t old_head_first = m->pending_evicts[0].first;
    uint64_t old_head_last = m->pending_evicts[0].last;
    size_t out = 0u;
    for (size_t i = 0u; i < m->pending_evict_count; i++) {
        evict_range e = m->pending_evicts[i];
        if (ev_first <= e.first && e.last <= ev_last) continue;
        m->pending_evicts[out++] = e;
    }
    if (out == m->pending_evict_count) return;
    m->pending_evict_count = out;
    uint64_t new_head_first = out > 0u ? m->pending_evicts[0].first : 0u;
    uint64_t new_head_last = out > 0u ? m->pending_evicts[0].last : 0u;
    if (new_head_first != old_head_first || new_head_last != old_head_last)
        publish_pending_eviction(m);
}

static void trim_pending_evictions_confirmed(mm_multi *m)
{
    size_t cout = 0u;
    for (size_t i = 0u; i < m->committed_evict_count; i++) {
        if (m->committed_evicts[i].last <= m->confirmed) continue;
        m->committed_evicts[cout++] = m->committed_evicts[i];
    }
    m->committed_evict_count = cout;

    if (m->pending_evict_count == 0u) return;
    uint64_t old_head_first = m->pending_evicts[0].first;
    uint64_t old_head_last = m->pending_evicts[0].last;
    size_t out = 0u;
    for (size_t i = 0u; i < m->pending_evict_count; i++) {
        evict_range e = m->pending_evicts[i];
        if (e.last <= m->confirmed) continue;
        if (e.first <= m->confirmed) e.first = m->confirmed + 1u;
        m->pending_evicts[out++] = e;
    }
    m->pending_evict_count = out;
    uint64_t new_head_first = out > 0u ? m->pending_evicts[0].first : 0u;
    uint64_t new_head_last = out > 0u ? m->pending_evicts[0].last : 0u;
    if (new_head_first != old_head_first || new_head_last != old_head_last)
        publish_pending_eviction(m);
}

/* Streaming segment scanner: validates header and every record CRC using
 * m->scan_buf (bounded 4 KiB buffer, no whole-segment RAM cache). */
typedef struct {
    size_t header_size;
    size_t frontier;
    size_t file_size;
    uint64_t first_seq;
    uint64_t last_seq;
    uint64_t records;
    uint32_t max_boot;
    uint64_t evict_seq;
    uint64_t evict_first;
    uint64_t evict_last;
} stream_scan;

static bool scan_segment_file(mm_multi *m, const char *path, const char *expect_key,
                              size_t expect_key_len, stream_scan *out, bool record_evictions)
{
    *out = (stream_scan){0};
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size < 0) { fclose(f); return false; }
    out->file_size = (size_t)st.st_size;

    uint8_t *buf = m->scan_buf;
    const size_t buf_cap = sizeof m->scan_buf;
    multi_yield_before_read(m, buf_cap);
    size_t buf_len = fread(buf, 1u, buf_cap, f);
    if (ferror(f)) { fclose(f); return false; }
    if (buf_len > 0u) multi_yield(m, 0u, buf_len);

    size_t hprobe = buf_len < MM_SEGMENT_HEADER_MAX ? buf_len : MM_SEGMENT_HEADER_MAX;
    mm_scan seg;
    if (mm_segment_scan(buf, hprobe, &seg) != MM_OK) { fclose(f); return false; }
    if (expect_key && (seg.key_len != expect_key_len || memcmp(seg.key, expect_key, expect_key_len) != 0)) {
        fclose(f);
        return false;
    }
    out->header_size = seg.header_size;
    out->frontier = seg.header_size;
    out->first_seq = seg.first_seq;
    out->max_boot = seg.boot;

    size_t buf_off = seg.header_size;
    uint64_t expected_seq = seg.first_seq;
    for (;;) {
        if (buf_len - buf_off < MM_RECORD_HEADER_SIZE) {
            size_t avail = buf_len - buf_off;
            if (avail > 0u && buf_off > 0u) memmove(buf, buf + buf_off, avail);
            buf_off = 0u;
            buf_len = avail;
            size_t want = buf_cap - buf_len;
            multi_yield_before_read(m, want);
            size_t got = fread(buf + buf_len, 1u, want, f);
            if (ferror(f)) break;
            buf_len += got;
            if (got > 0u) multi_yield(m, 0u, got);
            if (buf_len < MM_RECORD_HEADER_SIZE) break;
        }
        const uint8_t *rh = buf + buf_off;
        if (rh[0] != 'M' || rh[1] != 'R' || rh[2] != MM_WIRE_VERSION) break;
        uint8_t kind = rh[3];
        if (kind != MM_KIND_DATA && kind != MM_KIND_LOSS) break;
        uint32_t plen = mm_get32(rh + 4);
        uint64_t seq = mm_get64(rh + 8);
        uint32_t boot = mm_get32(rh + 24);
        uint32_t want_crc = mm_get32(rh + 28);
        if (plen > MM_RECORD_MAX_PAYLOAD || seq != expected_seq) break;

        uint32_t crc = mm_crc32(0u, rh, 28u);
        buf_off += MM_RECORD_HEADER_SIZE;
        uint8_t loss_payload[MM_LOSS_SIZE];
        size_t rem = plen;
        size_t off = 0;
        bool read_ok = true;
        while (rem) {
            if (buf_off == buf_len) {
                multi_yield_before_read(m, buf_cap);
                size_t got = fread(buf, 1u, buf_cap, f);
                if (ferror(f) || got == 0u) { read_ok = false; break; }
                buf_off = 0u;
                buf_len = got;
                multi_yield(m, 0u, got);
            }
            size_t avail = buf_len - buf_off;
            size_t take = rem < avail ? rem : avail;
            crc = mm_crc32(crc, buf + buf_off, take);
            if (kind == MM_KIND_LOSS && plen == MM_LOSS_SIZE && off + take <= MM_LOSS_SIZE)
                memcpy(loss_payload + off, buf + buf_off, take);
            buf_off += take;
            off += take;
            rem -= take;
        }
        if (!read_ok || crc != want_crc) break;
        if (kind == MM_KIND_LOSS) {
            mm_loss loss;
            if (plen == MM_LOSS_SIZE && mm_loss_decode(loss_payload, plen, seq, &loss) == MM_OK &&
                loss.kind == MM_LOSS_EVICTED) {
                out->evict_seq = seq;
                out->evict_first = loss.first;
                out->evict_last = loss.last;
                if (record_evictions)
                    remember_committed_eviction(m, seq, loss.first, loss.last);
            }
        }
        out->records++;
        out->last_seq = seq;
        if (boot > out->max_boot) out->max_boot = boot;
        out->frontier += MM_RECORD_HEADER_SIZE + (size_t)plen;
        multi_yield(m, 1u, 0u);
        if (expected_seq == UINT64_MAX) break;
        expected_seq++;
    }
    fclose(f);
    return true;
}

static void sorted_insert_oldest(uint64_t seqs[MM_MULTI_OLDEST_CACHE], size_t *count, uint64_t seq)
{
    size_t n = *count;
    size_t pos = 0;
    while (pos < n && seqs[pos] < seq) pos++;
    if (pos < n && seqs[pos] == seq) return;
    if (n < MM_MULTI_OLDEST_CACHE) {
        if (pos < n) memmove(seqs + pos + 1u, seqs + pos, (n - pos) * sizeof(seqs[0]));
        seqs[pos] = seq;
        *count = n + 1u;
    } else if (pos < MM_MULTI_OLDEST_CACHE) {
        if (pos + 1u < MM_MULTI_OLDEST_CACHE) {
            memmove(seqs + pos + 1u, seqs + pos,
                    (MM_MULTI_OLDEST_CACHE - 1u - pos) * sizeof(seqs[0]));
        }
        seqs[pos] = seq;
    }
}

static bool scan_medium_index(mm_multi *m, medium_state *med)
{
    med->segment_count = 0;
    med->newest_seq = 0;
    med->oldest_count = 0;
    med->oldest_complete = false;
    if (!med->mounted || !med->dir) return false;
    DIR *d = opendir(med->dir);
    if (!d) return false;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        multi_yield(m, 1u, 0u);
        uint64_t seq = 0;
        if (!parse_seg_name(e->d_name, &seq)) continue;
        med->segment_count++;
        if (seq > med->newest_seq) med->newest_seq = seq;
        sorted_insert_oldest(med->oldest_seqs, &med->oldest_count, seq);
    }
    closedir(d);
    med->oldest_complete = (med->segment_count <= MM_MULTI_OLDEST_CACHE);
    return true;
}

/* Locate newest segment <= from and oldest segment > from in a directory. */
static bool find_around(mm_multi *m, const char *dir, uint64_t from, uint64_t *before, uint64_t *after)
{
    *before = 0;
    *after = 0;
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        multi_yield(m, 1u, 0u);
        uint64_t seq = 0;
        if (!parse_seg_name(e->d_name, &seq)) continue;
        if (seq <= from) {
            if (seq > *before) *before = seq;
        } else if (*after == 0 || seq < *after) {
            *after = seq;
        }
    }
    closedir(d);
    return true;
}

static uint64_t free_percent(const medium_state *med)
{
    if (!med->free_space) return 100u;
    uint64_t total = 0, free_bytes = 0;
    if (!med->free_space(med->ctx, &total, &free_bytes) || !total) return 100u;
    return (free_bytes * 100u) / total;
}

static void retire_oldest(mm_multi *m)
{
    medium_state *med = &m->media[m->active];
    if (!med->mounted || !med->dir || !med->min_free_percent || !med->free_space) return;
    while (free_percent(med) < med->min_free_percent && med->segment_count > 1u) {
        multi_yield(m, 1u, 0u);
        if (med->oldest_count < 2u) {
            scan_medium_index(m, med);
            if (med->oldest_count < 2u || med->segment_count <= 1u) break;
        }
        uint64_t oldest = med->oldest_seqs[0];
        uint64_t next_first = med->oldest_seqs[1];
        bool other_has_same = false;
        for (size_t j = 0; j < m->medium_count; j++) {
            if (j == m->active) continue;
            const medium_state *other = &m->media[j];
            if (!other->mounted || !other->dir || other->segment_count == 0u ||
                other->newest_seq < oldest)
                continue;
            if (j == 0u && oldest > m->primary_through) continue;
            if (other->newest_seq == oldest) {
                other_has_same = true;
                break;
            }
            uint64_t cand = 0;
            if (other->oldest_count > 0u && other->oldest_seqs[0] > oldest) {
                cand = other->oldest_seqs[0];
            } else if (other->oldest_count > 0u &&
                       oldest <= other->oldest_seqs[other->oldest_count - 1u]) {
                for (size_t k = 0; k < other->oldest_count; k++) {
                    if (other->oldest_seqs[k] == oldest) {
                        other_has_same = true;
                        break;
                    }
                    if (other->oldest_seqs[k] > oldest) {
                        cand = other->oldest_seqs[k];
                        break;
                    }
                }
            } else {
                uint64_t before = 0, after = 0;
                if (find_around(m, other->dir, oldest, &before, &after)) {
                    if (before == oldest) other_has_same = true;
                    cand = after;
                }
            }
            if (other_has_same) break;
            if (j == 0u && cand > m->primary_through) cand = 0u;
            if (cand != 0u && cand < next_first) next_first = cand;
        }
        uint64_t retired_last = other_has_same ? 0u : (next_first - 1u);
        char path[MULTI_PATH_MAX];
        if (!format_seg_path(path, med->dir, oldest)) break;
        if (remove(path) != 0) break;
        med->oldest_count--;
        if (med->oldest_count > 0u) {
            memmove(med->oldest_seqs, med->oldest_seqs + 1u,
                    med->oldest_count * sizeof(med->oldest_seqs[0]));
        }
        med->segment_count--;
        m->retired_segments++;
        forget_cursors(m);
        if (retired_last > m->confirmed) {
            uint64_t ev_first = m->confirmed + 1u;
            if (oldest > ev_first) {
                for (size_t j = 0; j < m->medium_count; j++) {
                    if (j == m->active) continue;
                    const medium_state *other = &m->media[j];
                    bool readable = (j != 0u) || (other->oldest_seqs[0] <= m->primary_through);
                    if (other->mounted && other->segment_count > 0u &&
                        other->oldest_count > 0u && readable &&
                        other->oldest_seqs[0] < oldest) {
                        ev_first = oldest;
                        break;
                    }
                }
            }
            (void)add_pending_eviction(m, ev_first, retired_last);
        }
    }
}

static void index_add_segment(medium_state *med, uint64_t first_seq)
{
    bool was_empty = (med->segment_count == 0u);
    if (!was_empty && first_seq == med->newest_seq) {
        if (med->oldest_count == 0u) {
            med->oldest_seqs[0] = first_seq;
            med->oldest_count = 1u;
        }
        return;
    }
    med->segment_count++;
    if (first_seq > med->newest_seq) med->newest_seq = first_seq;
    if (med->oldest_count == 0u) {
        med->oldest_seqs[0] = first_seq;
        med->oldest_count = 1u;
        if (was_empty) med->oldest_complete = true;
    } else if (med->oldest_complete) {
        if (med->oldest_count < MM_MULTI_OLDEST_CACHE) {
            sorted_insert_oldest(med->oldest_seqs, &med->oldest_count, first_seq);
        } else {
            med->oldest_complete = false;
            if (first_seq < med->oldest_seqs[MM_MULTI_OLDEST_CACHE - 1u])
                sorted_insert_oldest(med->oldest_seqs, &med->oldest_count, first_seq);
        }
    } else if (first_seq < med->oldest_seqs[med->oldest_count - 1u]) {
        sorted_insert_oldest(med->oldest_seqs, &med->oldest_count, first_seq);
    }
}

static bool open_new_segment(mm_multi *m, uint64_t first_seq, uint32_t boot)
{
    close_open_segment(m);
    retire_oldest(m);
    medium_state *med = &m->media[m->active];
    if (!med->mounted || !med->dir) return false;
    char path[MULTI_PATH_MAX];
    if (!format_seg_path(path, med->dir, first_seq)) return false;
    forget_cursors(m);
    uint8_t header[MM_SEGMENT_HEADER_MAX];
    size_t hlen = mm_segment_header(header, sizeof header, m->key, m->config.stream.key_len,
                                    first_seq, boot);
    if (!hlen) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    if (fwrite(header, 1u, hlen, f) != hlen || fflush(f) != 0 || sync_fd(m, fileno(f)) < 0) {
        fclose(f);
        if (remove(path) == 0 && med->segment_count > 0u && med->newest_seq == first_seq)
            scan_medium_index(m, med);
        return false;
    }
    m->seg_file = f;
    m->seg_first = first_seq;
    m->seg_size = hlen;
    m->seg_next = first_seq;
    return true;
}

static void switch_to_fallback(mm_multi *m)
{
    close_open_segment(m);
    m->primary_through = m->high;
    m->active = 1u;
    forget_cursors(m);
}

static void handle_write_failure(mm_multi *m)
{
    m->write_errors++;
    close_open_segment(m);
    if (m->active != 0u || m->medium_count < 2u || !m->media[1].mounted) return;
    if (++m->primary_failures < m->failover_threshold) return;
    if (m->media[0].card_id) meta_set(m, "sd_bad", m->media[0].card_id);
    m->primary_held_off = true;
    m->primary_failures = 0;
    switch_to_fallback(m);
}

static mm_journal_status write_run_internal(mm_multi *m, const uint8_t *records, size_t len,
                                            uint64_t first_seq, uint64_t last_seq, uint32_t boot)
{
    if (!records || !len || !first_seq || last_seq < first_seq) return MM_JOURNAL_INVALID;
    /* Refuse non-monotonic writes before touching any segment file on disk. */
    if (first_seq <= m->high) return MM_JOURNAL_CONFLICT;
    medium_state *med = &m->media[m->active];
    if (!med->mounted) return MM_JOURNAL_IO;

    /* Split onto a fresh segment if size limit exceeded or sequence jumped. */
    if (m->seg_file && (m->seg_size + len > med->segment_bytes || first_seq != m->seg_next))
        close_open_segment(m);
    bool newly_opened = false;
    if (!m->seg_file) {
        if (!open_new_segment(m, first_seq, boot)) {
            handle_write_failure(m);
            return MM_JOURNAL_IO;
        }
        newly_opened = true;
    }
    if (fwrite(records, 1u, len, m->seg_file) != len ||
        fflush(m->seg_file) != 0 ||
        sync_fd(m, fileno(m->seg_file)) < 0) {
        uint64_t failed_first = m->seg_first;
        close_open_segment(m);
        if (newly_opened) {
            char path[MULTI_PATH_MAX];
            if (med->dir && format_seg_path(path, med->dir, failed_first) &&
                remove(path) == 0 && med->segment_count > 0u && med->newest_seq == failed_first) {
                scan_medium_index(m, med);
            }
        }
        handle_write_failure(m);
        return MM_JOURNAL_IO;
    }
    if (newly_opened) index_add_segment(med, first_seq);
    m->primary_failures = 0;
    m->seg_size += len;
    m->seg_next = last_seq + 1u;
    if (last_seq > m->high) m->high = last_seq;
    if (last_seq + 1u > m->next_seq) m->next_seq = last_seq + 1u;
    uint64_t persisted_floor = m->next_seq > m->floor_wanted ? m->next_seq : m->floor_wanted;
    meta_set(m, "floor", persisted_floor);
    return MM_JOURNAL_OK;
}

static mm_journal_status emit_eviction_record(mm_multi *m, uint64_t evict_first, uint64_t evict_last,
                                              uint64_t *seq_out)
{
    if (m->high == UINT64_MAX) return MM_JOURNAL_FULL;
    if (m->next_seq <= m->high) m->next_seq = m->high + 1u;
    if (m->next_seq < m->floor_wanted) m->next_seq = m->floor_wanted;
    if (m->next_seq <= evict_last) m->next_seq = evict_last + 1u;
    uint64_t seq = m->next_seq;
    uint8_t frame[LOSS_FRAME];
    mm_loss loss = {MM_LOSS_EVICTED, evict_first, evict_last};
    if (mm_loss_encode(frame + MM_RECORD_HEADER_SIZE, &loss, seq) != MM_OK)
        return MM_JOURNAL_INVALID;
    if (mm_record_header(frame, MM_KIND_LOSS, seq, 0u, m->boot,
                         frame + MM_RECORD_HEADER_SIZE, MM_LOSS_SIZE) != MM_OK)
        return MM_JOURNAL_INVALID;
    mm_journal_status st = write_run_internal(m, frame, sizeof frame, seq, seq, m->boot);
    if (st != MM_JOURNAL_OK) return st;
    remember_committed_eviction(m, seq, evict_first, evict_last);
    clear_covered_pending_evictions(m, evict_first, evict_last);
    if (seq_out) *seq_out = seq;
    return MM_JOURNAL_OK;
}

static void maybe_flush_pending_eviction(mm_multi *m)
{
    if (m->buffered_owner_slot || !m->emit_gap_loss) return;
    trim_pending_evictions_confirmed(m);
    while (m->pending_evict_count > 0u) {
        uint64_t first = m->pending_evicts[0].first;
        uint64_t last = m->pending_evicts[0].last;
        if (emit_eviction_record(m, first, last, NULL) != MM_JOURNAL_OK)
            break;
    }
}

static void scan_committed_evictions(mm_multi *m, const uint8_t *records, size_t len)
{
    size_t off = 0u;
    while (off + MM_RECORD_HEADER_SIZE <= len) {
        const uint8_t *rh = records + off;
        uint32_t plen = mm_get32(rh + 4);
        size_t total = MM_RECORD_HEADER_SIZE + (size_t)plen;
        if (total > len - off) break;
        if (rh[3] == MM_KIND_LOSS && plen == MM_LOSS_SIZE) {
            uint64_t seq = mm_get64(rh + 8);
            mm_loss loss;
            if (mm_loss_decode(rh + MM_RECORD_HEADER_SIZE, plen, seq, &loss) == MM_OK &&
                loss.kind == MM_LOSS_EVICTED) {
                remember_committed_eviction(m, seq, loss.first, loss.last);
                clear_covered_pending_evictions(m, loss.first, loss.last);
            }
        }
        off += total;
    }
}

mm_journal_status mm_multi_append_encoded(mm_multi *m, const uint8_t *records, size_t len,
                                          uint64_t first_seq, uint64_t last_seq, uint32_t boot)
{
    if (!m) return MM_JOURNAL_INVALID;
    mm_journal_status st = write_run_internal(m, records, len, first_seq, last_seq, boot);
    if (st == MM_JOURNAL_OK) {
        scan_committed_evictions(m, records, len);
        maybe_flush_pending_eviction(m);
    }
    return st;
}

mm_journal_status mm_multi_append_group(mm_multi *m, const mm_sample *rows, size_t count,
                                        uint64_t *first_seq)
{
    if (!m || !first_seq || (!rows && count)) return MM_JOURNAL_INVALID;
    *first_seq = 0;
    if (m->buffered_owner_slot) return MM_JOURNAL_BUSY;
    if (!count) return MM_JOURNAL_OK;
    if (m->next_seq < m->floor_wanted) m->next_seq = m->floor_wanted;
    if (count > UINT64_MAX - m->next_seq) return MM_JOURNAL_FULL;

    size_t total = 0;
    size_t limit = m->media[m->active].segment_bytes - (28u + m->config.stream.key_len);
    for (size_t i = 0; i < count; i++) {
        if ((!rows[i].payload && rows[i].len) || rows[i].len > MM_RECORD_MAX_PAYLOAD)
            return MM_JOURNAL_INVALID;
        size_t n = MM_RECORD_HEADER_SIZE + (size_t)rows[i].len;
        if (n > limit - total) return MM_JOURNAL_TOO_SMALL;
        total += n;
    }
    uint8_t *buf = mm_alloc(m->alloc, total);
    if (!buf) return MM_JOURNAL_NOMEM;
    uint64_t first = m->next_seq;
    size_t off = 0;
    mm_journal_status st = MM_JOURNAL_OK;
    for (size_t i = 0; i < count; i++) {
        const mm_sample *r = &rows[i];
        uint32_t b = r->boot ? r->boot : m->boot;
        if (mm_record_header(buf + off, r->kind, first + i, r->mono_us, b,
                             r->payload, r->len) != MM_OK) {
            st = MM_JOURNAL_INVALID;
            break;
        }
        off += MM_RECORD_HEADER_SIZE;
        if (r->len) memcpy(buf + off, r->payload, r->len);
        off += r->len;
    }
    if (st == MM_JOURNAL_OK) {
        uint32_t b0 = rows[0].boot ? rows[0].boot : m->boot;
        st = write_run_internal(m, buf, total, first, first + count - 1u, b0);
    }
    mm_free(m->alloc, buf);
    if (st == MM_JOURNAL_OK) {
        *first_seq = first;
        maybe_flush_pending_eviction(m);
    }
    return st;
}

static void cursor_set(read_cursor *cur, uint64_t seg_first, uint64_t next_seg_first,
                       long offset, uint64_t passed_seq)
{
    cur->segment_first = seg_first;
    cur->next_segment_first = next_seg_first;
    cur->offset = offset;
    cur->passed_seq = passed_seq;
}

/* Seek inside one open segment file to the first record with seq >= target.
 * Warm exact-offset sequential reads stay unbuffered to preserve stdio stream
 * position; cold and forward-skip scans parse consecutive headers from
 * m->scan_buf (4 KiB) to avoid per-record fread/fseek overhead. */
static mm_journal_status seek_record_stream(mm_multi *m, FILE *f, long *file_pos, read_cursor *cur,
                                            uint64_t seg_first, uint64_t next_seg_first,
                                            uint64_t target, bool probe_only,
                                            uint64_t *found_seq,
                                            uint8_t *out, size_t cap, size_t *used,
                                            bool *io_err)
{
    uint8_t *buf = m->scan_buf;
    const size_t buf_cap = sizeof m->scan_buf;
    long pos = 0;
    uint64_t passed = 0;
    long buf_base = 0;
    size_t buf_off = 0;
    size_t buf_len = 0;

    if (cur->segment_first == seg_first && target >= cur->passed_seq && cur->offset > 0) {
        pos = cur->offset;
        passed = cur->passed_seq;
        if (*file_pos != pos) {
            if (fseek(f, pos, SEEK_SET) != 0) {
                *file_pos = -1;
                *io_err = true;
                return MM_JOURNAL_IO;
            }
            *file_pos = pos;
        }
        /* Warm sequential fast-path: keep FILE *f aligned at record boundary. */
        if (!probe_only && target == cur->passed_seq) {
            long rec_start = *file_pos;
            uint8_t rh[MM_RECORD_HEADER_SIZE];
            multi_yield_before_read(m, sizeof rh);
            size_t got_rh = fread(rh, 1u, sizeof rh, f);
            if (got_rh != sizeof rh) {
                if (ferror(f)) {
                    *io_err = true;
                    *file_pos = -1;
                } else {
                    *file_pos = rec_start + (long)got_rh;
                }
                multi_yield(m, 0u, got_rh);
                cursor_set(cur, seg_first, next_seg_first, rec_start > 0 ? rec_start : pos, passed);
                return MM_JOURNAL_NOT_FOUND;
            }
            *file_pos = rec_start + (long)sizeof rh;
            multi_yield(m, 0u, sizeof rh);
            if (rh[0] != 'M' || rh[1] != 'R' || rh[2] != MM_WIRE_VERSION)
                return MM_JOURNAL_NOT_FOUND;
            uint32_t plen = mm_get32(rh + 4);
            uint64_t seq = mm_get64(rh + 8);
            if (plen > MM_RECORD_MAX_PAYLOAD || !seq) return MM_JOURNAL_NOT_FOUND;
            size_t total = MM_RECORD_HEADER_SIZE + (size_t)plen;
            if (seq >= target) {
                *found_seq = seq;
                if (seq > target) {
                    cursor_set(cur, seg_first, next_seg_first, rec_start, seq);
                    return MM_JOURNAL_OK;
                }
                if (used) *used = total;
                if (cap < total) {
                    cursor_set(cur, seg_first, next_seg_first, rec_start, seq);
                    if (fseek(f, rec_start, SEEK_SET) == 0) *file_pos = rec_start;
                    else *file_pos = -1;
                    return MM_JOURNAL_TOO_SMALL;
                }
                memcpy(out, rh, sizeof rh);
                size_t copied = sizeof rh;
                size_t rem = plen;
                while (rem > 0u) {
                    size_t chunk = rem < buf_cap ? rem : buf_cap;
                    multi_yield_before_read(m, chunk);
                    size_t got_p = fread(out + copied, 1u, chunk, f);
                    if (got_p != chunk) {
                        if (ferror(f)) {
                            *io_err = true;
                            *file_pos = -1;
                        } else {
                            *file_pos += (long)got_p;
                        }
                        multi_yield(m, 0u, got_p);
                        return MM_JOURNAL_NOT_FOUND;
                    }
                    *file_pos += (long)chunk;
                    copied += chunk;
                    rem -= chunk;
                    multi_yield(m, 0u, chunk);
                }
                mm_record dec;
                size_t consumed = 0;
                if (mm_record_decode(out, total, &dec, &consumed) != MM_OK || consumed != total)
                    return MM_JOURNAL_NOT_FOUND;
                if (feof(f)) clearerr(f);
                cursor_set(cur, seg_first, next_seg_first, *file_pos, seq + 1u);
                multi_yield(m, 1u, 0u);
                return MM_JOURNAL_OK;
            }
            /* Warm cursor unexpectedly behind target: skip payload and fall into bulk scan. */
            if (fseek(f, (long)plen, SEEK_CUR) != 0) {
                *file_pos = -1;
                *io_err = true;
                return MM_JOURNAL_IO;
            }
            *file_pos += (long)plen;
            pos = *file_pos;
            passed = seq + 1u;
            multi_yield(m, 1u, (size_t)plen);
        }
        buf_base = pos;
    } else {
        if (*file_pos != 0) {
            if (fseek(f, 0, SEEK_SET) != 0) {
                *file_pos = -1;
                *io_err = true;
                return MM_JOURNAL_IO;
            }
            *file_pos = 0;
        }
        multi_yield_before_read(m, buf_cap);
        size_t n = fread(buf, 1u, buf_cap, f);
        if (ferror(f)) {
            *file_pos = -1;
            *io_err = true;
            return MM_JOURNAL_NOT_FOUND;
        }
        *file_pos = (long)n;
        if (n > 0u) multi_yield(m, 0u, n);
        size_t hprobe = n < MM_SEGMENT_HEADER_MAX ? n : MM_SEGMENT_HEADER_MAX;
        mm_scan sc;
        if (mm_segment_scan(buf, hprobe, &sc) != MM_OK)
            return MM_JOURNAL_NOT_FOUND;
        pos = (long)sc.header_size;
        passed = 0;
        buf_base = 0;
        buf_off = sc.header_size;
        buf_len = n;
    }

    for (;;) {
        long rec_start = buf_base + (long)buf_off;
        if (buf_len - buf_off < MM_RECORD_HEADER_SIZE) {
            size_t avail = buf_len - buf_off;
            if (avail > 0u && buf_off > 0u) memmove(buf, buf + buf_off, avail);
            buf_base = rec_start;
            buf_off = 0u;
            buf_len = avail;
            size_t want = buf_cap - buf_len;
            multi_yield_before_read(m, want);
            size_t got = fread(buf + buf_len, 1u, want, f);
            if (ferror(f)) {
                *io_err = true;
                *file_pos = -1;
                cursor_set(cur, seg_first, next_seg_first, rec_start > 0 ? rec_start : pos, passed);
                return MM_JOURNAL_NOT_FOUND;
            }
            buf_len += got;
            *file_pos = buf_base + (long)buf_len;
            if (got > 0u) multi_yield(m, 0u, got);
            if (buf_len < MM_RECORD_HEADER_SIZE) {
                cursor_set(cur, seg_first, next_seg_first, rec_start > 0 ? rec_start : pos, passed);
                return MM_JOURNAL_NOT_FOUND;
            }
        }

        const uint8_t *rh = buf + buf_off;
        if (rh[0] != 'M' || rh[1] != 'R' || rh[2] != MM_WIRE_VERSION)
            return MM_JOURNAL_NOT_FOUND;
        uint32_t plen = mm_get32(rh + 4);
        uint64_t seq = mm_get64(rh + 8);
        if (plen > MM_RECORD_MAX_PAYLOAD || !seq) return MM_JOURNAL_NOT_FOUND;
        size_t total = MM_RECORD_HEADER_SIZE + (size_t)plen;
        size_t avail = buf_len - buf_off;

        if (seq < target) {
            size_t skip_account = 0u;
            if (total <= avail) {
                buf_off += total;
            } else {
                size_t skip = total - avail;
                if (skip < buf_cap) {
                    /* Refill sequentially instead of fseek so small payloads stay zero-seek. */
                    buf_base += (long)buf_len;
                    multi_yield_before_read(m, buf_cap);
                    size_t got = fread(buf, 1u, buf_cap, f);
                    if (ferror(f)) {
                        *io_err = true;
                        *file_pos = -1;
                        return MM_JOURNAL_IO;
                    }
                    *file_pos = buf_base + (long)got;
                    if (got > 0u) multi_yield(m, 0u, got);
                    if (got < skip) {
                        pos = rec_start + (long)total;
                        passed = seq + 1u;
                        cursor_set(cur, seg_first, next_seg_first, pos, passed);
                        return MM_JOURNAL_NOT_FOUND;
                    }
                    buf_off = skip;
                    buf_len = got;
                } else {
                    if (fseek(f, (long)skip, SEEK_CUR) != 0) {
                        *file_pos = -1;
                        *io_err = true;
                        return MM_JOURNAL_IO;
                    }
                    buf_base = rec_start + (long)total;
                    buf_off = 0u;
                    buf_len = 0u;
                    *file_pos = buf_base;
                    skip_account = skip;
                }
            }
            pos = rec_start + (long)total;
            passed = seq + 1u;
            multi_yield(m, 1u, skip_account);
            continue;
        }

        /* Found first record with seq >= target. */
        *found_seq = seq;
        if (probe_only || seq > target) {
            /* Keep cursor positioned right BEFORE this record. */
            cursor_set(cur, seg_first, next_seg_first, rec_start, seq);
            if (probe_only && used) *used = total;
            return MM_JOURNAL_OK;
        }
        if (used) *used = total;
        if (cap < total) {
            cursor_set(cur, seg_first, next_seg_first, rec_start, seq);
            if (fseek(f, rec_start, SEEK_SET) == 0) *file_pos = rec_start;
            else *file_pos = -1;
            return MM_JOURNAL_TOO_SMALL;
        }
        if (total <= avail) {
            memcpy(out, rh, total);
            long end_pos = rec_start + (long)total;
            if (*file_pos != end_pos) {
                if (fseek(f, end_pos, SEEK_SET) != 0) {
                    *file_pos = -1;
                    *io_err = true;
                    return MM_JOURNAL_IO;
                }
                *file_pos = end_pos;
            } else if (feof(f)) {
                /* Bulk read may have reached EOF; clear sticky EOF before keeping f open. */
                clearerr(f);
            }
        } else {
            memcpy(out, rh, avail);
            size_t copied = avail;
            size_t rem = total - avail;
            while (rem > 0u) {
                size_t chunk = rem < buf_cap ? rem : buf_cap;
                multi_yield_before_read(m, chunk);
                size_t got_rem = fread(out + copied, 1u, chunk, f);
                if (got_rem != chunk) {
                    if (ferror(f)) {
                        *io_err = true;
                        *file_pos = -1;
                    } else {
                        *file_pos += (long)got_rem;
                    }
                    multi_yield(m, 0u, got_rem);
                    return MM_JOURNAL_NOT_FOUND;
                }
                *file_pos += (long)chunk;
                copied += chunk;
                rem -= chunk;
                multi_yield(m, 0u, chunk);
            }
        }
        mm_record dec;
        size_t consumed = 0;
        if (mm_record_decode(out, total, &dec, &consumed) != MM_OK || consumed != total)
            return MM_JOURNAL_NOT_FOUND;
        if (feof(f)) clearerr(f);
        cursor_set(cur, seg_first, next_seg_first, *file_pos, seq + 1u);
        return MM_JOURNAL_OK;
    }
}

static bool medium_readable_for(const mm_multi *m, size_t idx, uint64_t seq, bool *missing_expected)
{
    const medium_state *med = &m->media[idx];
    if (idx == 0u && seq > m->primary_through) return false;
    if (!med->mounted || !med->dir) {
        if (idx == 0u && med->expected && !m->primary_ejected) *missing_expected = true;
        return false;
    }
    return true;
}

static mm_journal_status try_segment_seek(mm_multi *m, const medium_state *med, read_cursor *cur,
                                          uint64_t seg_first, uint64_t next_seg_first,
                                          uint64_t target, bool probe_only,
                                          uint8_t *out, size_t cap, size_t *used,
                                          uint64_t *found_seq, bool *io_err,
                                          FILE **keep_file, long *keep_pos, bool *opened)
{
    *opened = false;
    *found_seq = 0;
    char path[MULTI_PATH_MAX];
    if (!format_seg_path(path, med->dir, seg_first)) return MM_JOURNAL_NOT_FOUND;
    FILE *f = fopen(path, "rb");
    if (!f) return MM_JOURNAL_NOT_FOUND;
    *opened = true;
    long file_pos = 0;
    mm_journal_status st = seek_record_stream(m, f, &file_pos, cur, seg_first, next_seg_first,
                                              target, probe_only, found_seq, out, cap, used, io_err);
    if (keep_file && !probe_only &&
        (st == MM_JOURNAL_OK || st == MM_JOURNAL_TOO_SMALL) && *found_seq == target) {
        *keep_file = f;
        *keep_pos = file_pos;
    } else {
        fclose(f);
    }
    return st;
}

/* Locate and seek to `target` on one mounted medium using the cursor fast-path
 * (0 opendir) before falling back to find_around(). */
static mm_journal_status medium_seek(mm_multi *m, medium_state *med, uint64_t target, bool probe_only,
                                     uint8_t *out, size_t cap, size_t *used,
                                     uint64_t *found_seq, uint64_t *after_out, bool *io_err,
                                     FILE **keep_file, long *keep_pos,
                                     uint64_t skip_seg_first)
{
    *found_seq = 0;
    if (after_out) *after_out = 0;
    uint64_t tried_seg = skip_seg_first;

    if (skip_seg_first != 0u &&
        med->cursor.segment_first == skip_seg_first &&
        med->cursor.next_segment_first != 0u &&
        target < med->cursor.next_segment_first) {
        if (after_out) *after_out = med->cursor.next_segment_first;
        return MM_JOURNAL_NOT_FOUND;
    }

    /* Fast-path 1: current cursor segment covers target. */
    if (med->cursor.segment_first != 0u &&
        med->cursor.segment_first != tried_seg &&
        target >= med->cursor.segment_first &&
        (med->cursor.next_segment_first == 0u || target < med->cursor.next_segment_first)) {
        uint64_t seg = med->cursor.segment_first;
        uint64_t next_seg = med->cursor.next_segment_first;
        bool opened = false, seg_io = false;
        mm_journal_status st = try_segment_seek(m, med, &med->cursor, seg, next_seg, target,
                                                probe_only, out, cap, used, found_seq,
                                                &seg_io, keep_file, keep_pos, &opened);
        if (opened) {
            tried_seg = seg;
            if (seg_io) *io_err = true;
            if (st == MM_JOURNAL_OK || st == MM_JOURNAL_TOO_SMALL) {
                if (probe_only) {
                    if (next_seg && after_out) *after_out = next_seg;
                    return st;
                }
                if (*found_seq == target) return st;
                return MM_JOURNAL_NOT_FOUND;
            }
            if (st == MM_JOURNAL_NOT_FOUND && !seg_io && next_seg != 0u) {
                if (after_out) *after_out = next_seg;
                return MM_JOURNAL_NOT_FOUND;
            }
        }
    }

    /* Fast-path 2: target lands directly on the cached next segment boundary. */
    if (med->cursor.next_segment_first != 0u &&
        med->cursor.next_segment_first != tried_seg &&
        target == med->cursor.next_segment_first) {
        uint64_t seg = med->cursor.next_segment_first;
        bool opened = false, seg_io = false;
        mm_journal_status st = try_segment_seek(m, med, &med->cursor, seg, 0u, target,
                                                probe_only, out, cap, used, found_seq,
                                                &seg_io, keep_file, keep_pos, &opened);
        if (opened) {
            tried_seg = seg;
            if (seg_io) *io_err = true;
            if (st == MM_JOURNAL_OK || st == MM_JOURNAL_TOO_SMALL) {
                if (probe_only || *found_seq == target) return st;
                return MM_JOURNAL_NOT_FOUND;
            }
        }
    }

    /* Cold/rollover fallback: scan directory to locate bracketing segments. */
    uint64_t before = 0, after = 0;
    if (!find_around(m, med->dir, target, &before, &after)) {
        *io_err = true;
        return MM_JOURNAL_NOT_FOUND;
    }
    if (after_out) *after_out = after;
    if (!before) return MM_JOURNAL_NOT_FOUND;
    if (before == tried_seg) {
        if (med->cursor.segment_first == before) med->cursor.next_segment_first = after;
        return MM_JOURNAL_NOT_FOUND;
    }
    bool opened = false, seg_io = false;
    mm_journal_status st = try_segment_seek(m, med, &med->cursor, before, after, target,
                                            probe_only, out, cap, used, found_seq,
                                            &seg_io, keep_file, keep_pos, &opened);
    if (!opened || seg_io) *io_err = true;
    return st;
}

mm_journal_status mm_multi_read(mm_multi *m, uint64_t seq, uint8_t *out, size_t cap, size_t *used)
{
    if (!m || !seq || !used || (!out && cap)) return MM_JOURNAL_INVALID;
    *used = 0;
    if (seq > m->high) return MM_JOURNAL_NOT_FOUND;
    bool missing = false;
    for (size_t k = 0; k < m->medium_count; k++) {
        size_t idx = (m->last_read_medium + k) % m->medium_count;
        if (!medium_readable_for(m, idx, seq, &missing)) continue;
        medium_state *med = &m->media[idx];
        uint64_t found = 0;
        bool io_err = false;
        size_t need = 0;
        mm_journal_status st = medium_seek(m, med, seq, false, out, cap, &need,
                                           &found, NULL, &io_err, NULL, NULL, 0u);
        if (st == MM_JOURNAL_OK && found == seq) {
            *used = need;
            m->last_read_medium = idx;
            return MM_JOURNAL_OK;
        }
        if (st == MM_JOURNAL_TOO_SMALL && found == seq) {
            *used = need;
            m->last_read_medium = idx;
            return MM_JOURNAL_TOO_SMALL;
        }
    }
    return MM_JOURNAL_NOT_FOUND;
}

static void reader_flush_and_close(mm_multi *m, reader_impl *impl)
{
    if (!impl->file) return;
    if (impl->epoch == m->cursor_epoch && impl->medium_idx < m->medium_count && impl->file_pos > 0) {
        medium_state *med = &m->media[impl->medium_idx];
        cursor_set(&med->cursor, impl->seg_first, impl->next_seg_first,
                   impl->file_pos, impl->passed_seq);
        m->last_read_medium = impl->medium_idx;
    }
    fclose(impl->file);
    impl->file = NULL;
    impl->seg_first = 0;
    impl->next_seg_first = 0;
    impl->passed_seq = 0;
    impl->file_pos = 0;
}

mm_journal_status mm_multi_reader_read(mm_multi *m, mm_journal_reader *r, uint64_t seq,
                                       uint8_t *out, size_t cap, size_t *used)
{
    if (!m || !r || !seq || !used || (!out && cap)) return MM_JOURNAL_INVALID;
    *used = 0;
    if (seq > m->high) return MM_JOURNAL_NOT_FOUND;

    reader_impl impl;
    memcpy(&impl, r, sizeof impl);

    size_t tried_medium = m->medium_count;
    uint64_t tried_seg = 0;

    if (impl.file) {
        bool missing = false;
        if (impl.epoch == m->cursor_epoch &&
            impl.medium_idx < m->medium_count &&
            medium_readable_for(m, impl.medium_idx, seq, &missing) &&
            seq >= impl.seg_first &&
            (impl.next_seg_first == 0u || seq < impl.next_seg_first)) {
            read_cursor cur = {
                .segment_first = impl.seg_first,
                .next_segment_first = impl.next_seg_first,
                .offset = impl.file_pos,
                .passed_seq = impl.passed_seq,
            };
            uint64_t found = 0;
            bool io_err = false;
            size_t need = 0;
            mm_journal_status st = seek_record_stream(m, impl.file, &impl.file_pos, &cur,
                                                      impl.seg_first, impl.next_seg_first,
                                                      seq, false, &found, out, cap, &need,
                                                      &io_err);
            if ((st == MM_JOURNAL_OK || st == MM_JOURNAL_TOO_SMALL) && found == seq) {
                impl.passed_seq = cur.passed_seq;
                *used = need;
                m->last_read_medium = impl.medium_idx;
                memcpy(r, &impl, sizeof impl);
                return st;
            }
            tried_medium = impl.medium_idx;
            tried_seg = impl.seg_first;
            impl.passed_seq = cur.passed_seq;
            impl.file_pos = cur.offset;
            reader_flush_and_close(m, &impl);
        } else {
            reader_flush_and_close(m, &impl);
        }
    }

    bool missing = false;
    for (size_t k = 0; k < m->medium_count; k++) {
        size_t idx = (m->last_read_medium + k) % m->medium_count;
        if (!medium_readable_for(m, idx, seq, &missing)) continue;
        medium_state *med = &m->media[idx];
        uint64_t found = 0;
        bool io_err = false;
        size_t need = 0;
        FILE *keep = NULL;
        long keep_pos = 0;
        uint64_t skip = (idx == tried_medium) ? tried_seg : 0u;
        mm_journal_status st = medium_seek(m, med, seq, false, out, cap, &need,
                                           &found, NULL, &io_err,
                                           &keep, &keep_pos, skip);
        if ((st == MM_JOURNAL_OK || st == MM_JOURNAL_TOO_SMALL) && found == seq) {
            impl.file = keep;
            impl.medium_idx = idx;
            impl.seg_first = med->cursor.segment_first;
            impl.next_seg_first = med->cursor.next_segment_first;
            impl.passed_seq = med->cursor.passed_seq;
            impl.file_pos = keep_pos;
            impl.epoch = m->cursor_epoch;
            m->last_read_medium = idx;
            *used = need;
            memcpy(r, &impl, sizeof impl);
            return st;
        }
        if (keep) fclose(keep);
    }

    memcpy(r, &impl, sizeof impl);
    return MM_JOURNAL_NOT_FOUND;
}

void mm_multi_reader_close(mm_multi *m, mm_journal_reader *r)
{
    if (!m || !r) return;
    reader_impl impl;
    memcpy(&impl, r, sizeof impl);
    reader_flush_and_close(m, &impl);
    memcpy(r, &impl, sizeof impl);
}

static mm_journal_status probe_next(mm_multi *m, uint64_t from, uint64_t *seq_out, bool allow_evict_emit)
{
    if (!m || !from || !seq_out) return MM_JOURNAL_INVALID;
    *seq_out = 0;
    if (from > m->high) return MM_JOURNAL_NOT_FOUND;

    uint64_t lowest = UINT64_MAX;
    bool err = false;
    for (size_t k = 0; k < m->medium_count; k++) {
        size_t idx = (m->last_read_medium + k) % m->medium_count;
        bool missing = false;
        if (!medium_readable_for(m, idx, from, &missing)) {
            if (missing) err = true;
            continue;
        }
        medium_state *med = &m->media[idx];
        uint64_t found = 0, after = 0;
        bool io_err = false;
        mm_journal_status st = medium_seek(m, med, from, true, NULL, 0, NULL,
                                           &found, &after, &io_err, NULL, NULL, 0u);
        if (io_err) err = true;
        if (after && after < lowest) lowest = after;
        if (st == MM_JOURNAL_OK && found == from) {
            m->last_read_medium = idx;
            m->skip_wait_count = 0;
            *seq_out = from;
            return MM_JOURNAL_OK;
        }
        if (st == MM_JOURNAL_OK && found > from && found < lowest) lowest = found;
    }

    if (lowest == UINT64_MAX) return MM_JOURNAL_NOT_FOUND;

    /* Missing `from` while `lowest` exists: hold back skipping on unreadable/missing medium. */
    if (err) {
        if (m->skip_waiting_from == from) m->skip_wait_count++;
        else { m->skip_waiting_from = from; m->skip_wait_count = 1u; }
        if (m->skip_wait_count < m->skip_waits) return MM_JOURNAL_BUSY;
    }
    m->skip_wait_count = 0;

    if (allow_evict_emit && m->emit_gap_loss) {
        uint64_t gap_first = from <= m->confirmed ? m->confirmed + 1u : from;
        uint64_t gap_last = lowest - 1u;
        if (gap_first > gap_last) {
            m->skipped_seqs += (lowest - from);
            *seq_out = lowest;
            return MM_JOURNAL_OK;
        }
        uint64_t cov_seq = 0u;
        if (find_committed_eviction(m, gap_first, &cov_seq)) {
            m->skipped_seqs += (lowest - from);
            *seq_out = cov_seq;
            return MM_JOURNAL_OK;
        }
        if (m->buffered_owner_slot) {
            (void)add_pending_eviction(m, gap_first, gap_last);
            return MM_JOURNAL_BUSY;
        }
        m->skipped_seqs += (lowest - from);
        uint64_t ev_seq = 0;
        if (emit_eviction_record(m, gap_first, gap_last, &ev_seq) == MM_JOURNAL_OK) {
            *seq_out = ev_seq;
            return MM_JOURNAL_OK;
        }
        *seq_out = lowest;
        return MM_JOURNAL_OK;
    }
    m->skipped_seqs += (lowest - from);
    *seq_out = lowest;
    return MM_JOURNAL_OK;
}

mm_journal_status mm_multi_next(mm_multi *m, uint64_t from, uint64_t *seq)
{
    return probe_next(m, from, seq, false);
}

mm_journal_status mm_multi_delivery_start(mm_multi *m, uint64_t from, uint64_t *seq)
{
    return probe_next(m, from, seq, true);
}

mm_journal_status mm_multi_confirm(mm_multi *m, const mm_receipt *receipt)
{
    if (!m || !receipt) return MM_JOURNAL_INVALID;
    const mm_journal_config *c = &m->config;
    if (receipt->role != c->role || receipt->issuer != c->issuer ||
        receipt->destination != c->destination || !mm_stream_equal(&receipt->stream, &c->stream))
        return MM_JOURNAL_CONFLICT;
    uint64_t through = receipt->through;
    if (through > m->high) return MM_JOURNAL_INVALID;
    if (through <= m->confirmed) return MM_JOURNAL_OK;
    if (!meta_set(m, "acked", through)) return MM_JOURNAL_IO;
    m->confirmed = through;
    trim_pending_evictions_confirmed(m);
    return MM_JOURNAL_OK;
}

mm_journal_status mm_multi_confirm_custody(mm_multi *m, uint64_t authenticated_custodian,
                                           const mm_receipt *receipt)
{
    if (!m || !receipt || !authenticated_custodian) return MM_JOURNAL_INVALID;
    const mm_journal_config *c = &m->config;
    if (receipt->role != MM_CUSTODY || receipt->issuer != authenticated_custodian ||
        receipt->destination != c->destination || !mm_stream_equal(&receipt->stream, &c->stream))
        return MM_JOURNAL_CONFLICT;
    uint64_t through = receipt->through;
    if (through > m->high) return MM_JOURNAL_INVALID;
    if (through <= m->confirmed) return MM_JOURNAL_OK;
    if (!meta_set(m, "acked", through)) return MM_JOURNAL_IO;
    m->confirmed = through;
    trim_pending_evictions_confirmed(m);
    return MM_JOURNAL_OK;
}

mm_journal_status mm_multi_reclaim(mm_multi *m)
{
    if (!m) return MM_JOURNAL_INVALID;
    if (m->confirmed == 0u) return MM_JOURNAL_OK;
    for (size_t i = 0; i < m->medium_count; i++) {
        medium_state *med = &m->media[i];
        if (!med->mounted || !med->dir || !med->reclaim_confirmed) continue;
        if (med->segment_count == 0u ||
            (med->oldest_count > 0u && med->oldest_seqs[0] > m->confirmed))
            continue;
        DIR *d = opendir(med->dir);
        if (!d) continue;

        uint64_t boundary = 0;
        bool removed_any = false;

        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            multi_yield(m, 1u, 0u);
            uint64_t first = 0;
            if (!parse_seg_name(e->d_name, &first)) continue;
            if (first > m->confirmed) continue;
            if (boundary == 0u) {
                boundary = first;
                continue;
            }
            uint64_t older;
            if (first < boundary) {
                older = first;
            } else {
                older = boundary;
                boundary = first;
            }
            bool is_active_open = (i == m->active && m->seg_file && older == m->seg_first);
            char path[MULTI_PATH_MAX];
            if (!is_active_open && format_seg_path(path, med->dir, older) && remove(path) == 0) {
                removed_any = true;
            }
        }
        closedir(d);

        if (boundary != 0u) {
            bool is_active_open = (i == m->active && m->seg_file && boundary == m->seg_first);
            if (!is_active_open) {
                char path[MULTI_PATH_MAX];
                stream_scan sc;
                if (format_seg_path(path, med->dir, boundary) &&
                    scan_segment_file(m, path, m->key, m->config.stream.key_len, &sc, false) &&
                    sc.records > 0u && sc.last_seq <= m->confirmed &&
                    remove(path) == 0) {
                    removed_any = true;
                }
            }
        }

        if (removed_any) {
            scan_medium_index(m, med);
            forget_cursors(m);
        }
    }
    return MM_JOURNAL_OK;
}

mm_journal_status mm_multi_raise_floor(mm_multi *m, uint64_t floor)
{
    if (!m || !floor) return MM_JOURNAL_INVALID;
    if (floor > m->floor_wanted) m->floor_wanted = floor;
    if (floor > m->next_seq) {
        m->next_seq = floor;
        if (!meta_set(m, "floor", floor)) return MM_JOURNAL_IO;
    }
    return MM_JOURNAL_OK;
}

mm_eject_result mm_multi_eject_primary(mm_multi *m, bool force, uint64_t *unacked_out)
{
    if (unacked_out) *unacked_out = 0;
    if (!m || m->medium_count == 0u || !m->media[0].mounted) return MM_EJECT_NO_CARD;
    if (m->active == 0u && (m->medium_count < 2u || !m->media[1].mounted))
        return MM_EJECT_NO_FALLBACK;
    if (m->active == 0u) {
        switch_to_fallback(m);
        m->primary_failures = 0;
    }
    uint64_t unacked = m->primary_through > m->confirmed ? m->primary_through - m->confirmed : 0u;
    if (unacked_out) *unacked_out = unacked;
    if (unacked > 0u && !force) return MM_EJECT_UNACKED;
    forget_cursors(m);
    m->media[0].mounted = false;
    m->media[0].card_id = 0;
    mm_free(m->alloc, m->media[0].dir);
    m->media[0].dir = NULL;
    m->media[0].segment_count = 0;
    m->media[0].newest_seq = 0;
    m->media[0].oldest_count = 0;
    m->media[0].oldest_complete = false;
    m->primary_ejected = true;
    m->primary_held_off = false;
    return MM_EJECT_EJECTED;
}

mm_mount_result mm_multi_mount_primary(mm_multi *m, const char *dir, uint64_t card_id,
                                       mm_free_space_fn free_space, void *free_ctx)
{
    if (!m || m->medium_count == 0u || !m->media[0].expected || !dir)
        return MM_MOUNT_NO_SLOT;
    char *copy = mm_strdup(m->alloc, dir);
    if (!copy) return MM_MOUNT_NO_SLOT;
    mm_free(m->alloc, m->media[0].dir);
    m->media[0].dir = copy;
    m->media[0].mounted = true;
    m->media[0].card_id = card_id;
    m->media[0].free_space = free_space;
    m->media[0].ctx = free_ctx;
    scan_medium_index(m, &m->media[0]);
    m->primary_ejected = false;
    forget_cursors(m);

    uint64_t bad = meta_get(m, "sd_bad", 0u);
    if (bad && card_id && card_id != bad) {
        meta_erase(m, "sd_bad");
        bad = 0;
    }
    if (bad && card_id && card_id == bad && m->medium_count >= 2u && m->media[1].mounted) {
        m->primary_through = m->high;
        m->primary_held_off = true;
        return MM_MOUNT_HOLD_OFF;
    }
    if (m->active != 0u) {
        close_open_segment(m);
        m->active = 0u;
        m->primary_through = UINT64_MAX;
        m->primary_failures = 0;
    }
    m->primary_held_off = false;
    return MM_MOUNT_JOURNAL;
}

bool mm_multi_trust_primary(mm_multi *m)
{
    if (!m) return false;
    bool had = meta_erase(m, "sd_bad");
    m->primary_held_off = false;
    return had;
}

void mm_multi_stats_get(const mm_multi *m, mm_multi_stats *out)
{
    const medium_state *med = &m->media[m->active];
    *out = (mm_multi_stats){
        .active_medium = m->active,
        .primary_mounted = m->medium_count > 0u && m->media[0].mounted,
        .fallback_mounted = m->medium_count > 1u && m->media[1].mounted,
        .primary_held_off = m->primary_held_off,
        .primary_ejected = m->primary_ejected,
        .boot = m->boot,
        .next_seq = m->next_seq,
        .confirmed = m->confirmed,
        .primary_through = m->primary_through,
        .oldest_seq = (med->mounted && med->oldest_count > 0u) ? med->oldest_seqs[0] : 0u,
        .segment_count = med->mounted ? med->segment_count : 0u,
        .segment_bytes = 0u,
        .retired_segments = m->retired_segments,
        .write_errors = m->write_errors,
        .skipped_seqs = m->skipped_seqs,
        .recovered_tail = m->recovered_tail,
        .high = m->high,
        .primary_failures = m->primary_failures,
    };
}

bool mm_multi_usage_get(const mm_multi *m, size_t medium_index, mm_multi_usage *out)
{
    if (!m || !out || medium_index >= m->medium_count) return false;
    const medium_state *med = &m->media[medium_index];
    if (!med->mounted || !med->dir) return false;
    DIR *d = opendir(med->dir);
    if (!d) return false;
    *out = (mm_multi_usage){0};
    yield_state ys = {.fn = m->yield.fn, .ctx = m->yield.ctx};
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        yield_account(&ys, 1u, 0u);
        uint64_t first = 0;
        if (!parse_seg_name(e->d_name, &first)) continue;
        out->segment_count++;
        if (out->oldest_seq == 0u || first < out->oldest_seq) out->oldest_seq = first;
        if (first > out->newest_seq) out->newest_seq = first;
        char path[MULTI_PATH_MAX];
        struct stat st;
        if (format_seg_path(path, med->dir, first) && stat(path, &st) == 0 && st.st_size > 0)
            out->segment_bytes += (uint64_t)st.st_size;
    }
    closedir(d);
    return true;
}

void mm_multi_set_barrier(mm_multi *m, mm_journal_barrier barrier, void *context)
{
    m->barrier = barrier;
    m->barrier_ctx = context;
}

uint64_t mm_multi_prefix(const mm_multi *m) { return m->high; }
uint64_t mm_multi_high(const mm_multi *m) { return m->high; }
uint64_t mm_multi_confirmed(const mm_multi *m) { return m->confirmed; }
uint64_t mm_multi_missed(const mm_multi *m) { (void)m; return 0u; }
uint64_t mm_multi_next_seq(const mm_multi *m) { return m->next_seq; }
uint32_t mm_multi_boot(const mm_multi *m) { return m->boot; }
size_t mm_multi_active_medium(const mm_multi *m) { return m->active; }
bool mm_multi_emit_gap_loss(const mm_multi *m) { return m->emit_gap_loss; }

bool mm_multi_claim_buffered(mm_multi *m, mm_multi **owner_slot)
{
    if (!m || !owner_slot || m->buffered_owner_slot) return false;
    m->buffered_owner_slot = owner_slot;
    *owner_slot = m;
    return true;
}

void mm_multi_release_buffered(mm_multi *m)
{
    if (!m) return;
    if (m->buffered_owner_slot) {
        *m->buffered_owner_slot = NULL;
        m->buffered_owner_slot = NULL;
    }
}

bool mm_multi_peek_pending_eviction(const mm_multi *m, uint64_t last_seen_gen,
                                    uint64_t *first_out, uint64_t *last_out,
                                    uint64_t *gen_out)
{
    if (!m || !first_out || !last_out || !gen_out) return false;
    uint64_t g1 = atomic_load_explicit(&m->pending_evict_gen, memory_order_acquire);
    if ((g1 & 1u) != 0u || g1 == last_seen_gen) return false;
    uint64_t f = atomic_load_explicit(&m->pending_evict_pub_first, memory_order_relaxed);
    uint64_t l = atomic_load_explicit(&m->pending_evict_pub_last, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    uint64_t g2 = atomic_load_explicit(&m->pending_evict_gen, memory_order_relaxed);
    if (g1 != g2 || f == 0u || l < f) return false;
    *first_out = f;
    *last_out = l;
    *gen_out = g1;
    return true;
}

bool mm_multi_get_pending_eviction(const mm_multi *m, uint64_t *first_out, uint64_t *last_out)
{
    if (!m || !first_out || !last_out || m->pending_evict_count == 0u) return false;
    *first_out = m->pending_evicts[0].first;
    *last_out = m->pending_evicts[0].last;
    return *first_out != 0u && *last_out >= *first_out;
}

static void scan_older_segments_for_eviction(mm_multi *m, uint64_t gap_first, uint64_t gap_last)
{
    for (size_t i = 0u; i < m->medium_count; i++) {
        const medium_state *med = &m->media[i];
        if (!med->mounted || !med->dir) continue;
        DIR *d = opendir(med->dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            multi_yield(m, 1u, 0u);
            uint64_t seq = 0u;
            if (!parse_seg_name(e->d_name, &seq)) continue;
            if (seq == med->newest_seq) continue;
            if (i == 0u && seq > m->primary_through) continue;
            char path[MULTI_PATH_MAX];
            if (!format_seg_path(path, med->dir, seq)) continue;
            stream_scan sc;
            (void)scan_segment_file(m, path, m->key, m->config.stream.key_len, &sc, true);
            if (committed_eviction_covers_range(m, gap_first, gap_last)) {
                closedir(d);
                return;
            }
        }
        closedir(d);
    }
}

mm_journal_status mm_multi_open(mm_multi **out, const mm_journal_config *config,
                                const mm_multi_options *options)
{
    if (!out || !config || !options || options->medium_count == 0u ||
        options->medium_count > MM_MULTI_MAX_MEDIA || config->mode != MM_JOURNAL_ORIGIN)
        return MM_JOURNAL_INVALID;
    *out = NULL;
    const mm_allocator *alloc = options->allocator;
    mm_multi *m = mm_calloc(alloc, 1u, sizeof *m);
    if (!m) return MM_JOURNAL_NOMEM;
    m->alloc = alloc;
    m->config = *config;
    memcpy(m->key, config->stream.key, config->stream.key_len);
    m->config.stream.key = m->key;
    m->medium_count = options->medium_count;
    m->meta = options->meta;
    m->failover_threshold = options->failover_threshold ? options->failover_threshold : 3u;
    m->skip_waits = options->skip_waits ? options->skip_waits : 3u;
    m->emit_gap_loss = options->emit_gap_loss;
    m->yield.fn = options->yield_fn;
    m->yield.ctx = options->yield_ctx;
    m->primary_through = UINT64_MAX;
    atomic_init(&m->pending_evict_gen, 0u);
    atomic_init(&m->pending_evict_pub_first, 0u);
    atomic_init(&m->pending_evict_pub_last, 0u);

    for (size_t i = 0; i < options->medium_count; i++) {
        const mm_medium_config *mc = &options->media[i];
        size_t lim = mc->segment_bytes ? mc->segment_bytes : (256u * 1024u);
        if (lim < 512u || lim > MM_JOURNAL_SEGMENT_MAX) {
            mm_multi_close(m);
            return MM_JOURNAL_INVALID;
        }
        m->media[i].segment_bytes = lim;
        m->media[i].min_free_percent = mc->min_free_percent;
        m->media[i].reclaim_confirmed = mc->reclaim_confirmed;
        m->media[i].expected = mc->expected;
        m->media[i].card_id = mc->card_id;
        m->media[i].free_space = mc->free_space;
        m->media[i].ctx = mc->ctx;
        if (mc->dir) {
            m->media[i].dir = mm_strdup(alloc, mc->dir);
            if (!m->media[i].dir) { mm_multi_close(m); return MM_JOURNAL_NOMEM; }
            m->media[i].mounted = true;
        }
    }

    /* Choose default local metadata directory (prefer fallback/flash if mounted). */
    const char *mdir = NULL;
    if (m->medium_count > 1u && m->media[1].mounted) mdir = m->media[1].dir;
    else if (m->media[0].mounted) mdir = m->media[0].dir;
    if (!mdir) { mm_multi_close(m); return MM_JOURNAL_IO; }
    if (!m->meta) {
        m->meta_dir = mm_strdup(alloc, mdir);
        if (!m->meta_dir) { mm_multi_close(m); return MM_JOURNAL_NOMEM; }
        load_local_meta(m);
    }

    /* Apply CID bad-card hold-off policy. */
    uint64_t bad = meta_get(m, "sd_bad", 0u);
    if (m->media[0].mounted && m->media[0].card_id && bad && m->media[0].card_id != bad) {
        meta_erase(m, "sd_bad");
        bad = 0;
    }
    bool fallback_ok = m->medium_count > 1u && m->media[1].mounted;
    bool hold_off = m->media[0].mounted && m->media[0].card_id && bad &&
                    m->media[0].card_id == bad && fallback_ok;
    if (hold_off) {
        m->primary_held_off = true;
        m->active = 1u;
    } else if (m->media[0].mounted) {
        m->active = 0u;
    } else if (fallback_ok) {
        m->active = 1u;
    } else {
        mm_multi_close(m);
        return MM_JOURNAL_IO;
    }

    uint64_t floor = meta_get(m, "floor", 1u);
    if (options->initial_floor > floor) floor = options->initial_floor;
    if (floor < 1u) floor = 1u;
    m->next_seq = floor;
    m->floor_wanted = floor;
    m->confirmed = meta_get(m, "acked", 0u);

    /* Recover newest segment across all mounted media, truncating torn tail on active. */
    uint32_t max_boot = (uint32_t)meta_get(m, "boot", 0u);
    for (size_t i = 0; i < m->medium_count; i++) {
        if (!m->media[i].mounted) continue;
        scan_medium_index(m, &m->media[i]);
        uint64_t newest = m->media[i].newest_seq;
        if (!newest) continue;
        char path[MULTI_PATH_MAX];
        if (!format_seg_path(path, m->media[i].dir, newest)) continue;
        stream_scan sc;
        if (!scan_segment_file(m, path, m->key, m->config.stream.key_len, &sc, true)) continue;
        uint64_t cand_next = sc.records > 0 ? sc.last_seq + 1u : sc.first_seq;
        if (cand_next > m->next_seq) m->next_seq = cand_next;
        if (sc.records > 0 && sc.last_seq > m->high) m->high = sc.last_seq;
        if (sc.max_boot > max_boot) max_boot = sc.max_boot;
        if (i == m->active) {
            if (sc.frontier < sc.file_size) {
                if (truncate(path, (off_t)sc.frontier) == 0)
                    m->recovered_tail = (uint32_t)(sc.file_size - sc.frontier);
            }
            if (sc.frontier < m->media[i].segment_bytes) {
                m->seg_file = fopen(path, "ab");
                if (m->seg_file) {
                    m->seg_first = sc.first_seq;
                    m->seg_size = sc.frontier;
                    m->seg_next = cand_next;
                }
            }
        }
    }

    if (m->confirmed > m->high) m->high = m->confirmed;
    if (m->next_seq > 1u && m->next_seq - 1u > m->high && m->confirmed >= m->next_seq - 1u)
        m->high = m->next_seq - 1u;
    if (m->high >= m->next_seq && m->high < UINT64_MAX) m->next_seq = m->high + 1u;
    if (hold_off) m->primary_through = m->next_seq > 1u ? m->next_seq - 1u : 0u;
    m->boot = max_boot + 1u;
    meta_set(m, "boot", m->boot);
    meta_set(m, "floor", m->next_seq);

    /* Re-derive any uncovered prefix gap from the scanned segment indices without
     * persisting extra metadata keys; scan older segments before queuing so a
     * committed MM_LOSS_EVICTED in a non-newest segment is never duplicated. */
    bool missing_expected = (m->medium_count > 0u && m->media[0].expected && !m->media[0].mounted);
    if (m->emit_gap_loss && !missing_expected) {
        uint64_t min_oldest = 0u;
        for (size_t i = 0u; i < m->medium_count; i++) {
            const medium_state *med = &m->media[i];
            if (!med->mounted || med->oldest_count == 0u) continue;
            uint64_t o = med->oldest_seqs[0];
            if (i == 0u && o > m->primary_through) continue;
            if (min_oldest == 0u || o < min_oldest) min_oldest = o;
        }
        if (min_oldest > 0u && min_oldest > m->confirmed + 1u) {
            uint64_t gap_first = m->confirmed + 1u;
            uint64_t gap_last = min_oldest - 1u;
            if (!committed_eviction_covers_range(m, gap_first, gap_last))
                scan_older_segments_for_eviction(m, gap_first, gap_last);
            if (!committed_eviction_covers_range(m, gap_first, gap_last))
                (void)add_pending_eviction(m, gap_first, gap_last);
        }
    }

    *out = m;
    return MM_JOURNAL_OK;
}

void mm_multi_close(mm_multi *m)
{
    if (!m) return;
    mm_multi_release_buffered(m);
    close_open_segment(m);
    for (size_t i = 0; i < m->medium_count; i++) mm_free(m->alloc, m->media[i].dir);
    mm_free(m->alloc, m->meta_dir);
    mm_free(m->alloc, m);
}
