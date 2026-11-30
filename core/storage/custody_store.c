// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/custody.h"
#include "micromeerschaum/peer.h"
#include "../src/le.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CUSTODY_INDEX_FILE "custody.idx"
#define CUSTODY_INDEX_TMP  "custody.idx.tmp"
#define CUSTODY_PATH_MAX 320u

typedef struct {
    uint64_t origin;
    uint64_t generation;
    char key[MM_KEY_MAX];
    size_t key_len;
    uint32_t key_crc;
    uint64_t last_used;
    uint64_t drain_epoch;
    mm_journal *journal;
} custody_slot;

struct mm_custody_store {
    mm_custody_options opt;
    const mm_allocator *alloc;
    char *root_dir;
    custody_slot *slots;
    size_t count;
    uint64_t use_clock;
    uint64_t drain_epoch;
    mm_journal *draining_journal;
};

static bool slot_is_drained(const mm_custody_store *s, const custody_slot *sl)
{
    return sl->journal != NULL &&
           sl->journal != s->draining_journal &&
           !mm_journal_needs_reopen(sl->journal) &&
           mm_journal_confirmed(sl->journal) >= mm_journal_high(sl->journal);
}

static bool slot_path(char out[CUSTODY_PATH_MAX], const char *root,
                      uint64_t origin, uint64_t generation, uint32_t key_crc)
{
    int n = snprintf(out, CUSTODY_PATH_MAX, "%s/c_%016" PRIx64 "_%016" PRIx64 "_%08" PRIx32 ".mmv",
                     root, origin, generation, key_crc);
    return n > 0 && (size_t)n < CUSTODY_PATH_MAX;
}

static void close_and_unlink_slot(const mm_custody_store *s, custody_slot *sl)
{
    char path[CUSTODY_PATH_MAX];
    bool has_path = slot_path(path, s->root_dir, sl->origin, sl->generation, sl->key_crc);
    mm_journal_close(sl->journal);
    sl->journal = NULL;
    if (has_path) (void)unlink(path);
}

#ifndef ESP_PLATFORM
static bool sync_dir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    if (close(fd) < 0 || rc < 0) return false;
    return true;
}
#endif

static bool save_index_filtered(mm_custody_store *s, bool skip_drained, size_t skip_idx)
{
    char tmp[CUSTODY_PATH_MAX], dst[CUSTODY_PATH_MAX];
    int a = snprintf(tmp, sizeof tmp, "%s/%s", s->root_dir, CUSTODY_INDEX_TMP);
    int b = snprintf(dst, sizeof dst, "%s/%s", s->root_dir, CUSTODY_INDEX_FILE);
    if (a <= 0 || (size_t)a >= sizeof tmp || b <= 0 || (size_t)b >= sizeof dst) return false;

    uint32_t kept = 0u;
    for (size_t i = 0; i < s->count; i++) {
        if (i == skip_idx) continue;
        if (skip_drained && slot_is_drained(s, &s->slots[i])) continue;
        kept++;
    }

    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    uint8_t head[12] = {'M','M','C','I',1,0,0,0};
    mm_put32(head + 8u, kept);
    uint32_t crc = mm_crc32(0u, head, sizeof head);
    bool ok = fwrite(head, 1u, sizeof head, f) == sizeof head;
    for (size_t i = 0; ok && i < s->count; i++) {
        if (i == skip_idx) continue;
        if (skip_drained && slot_is_drained(s, &s->slots[i])) continue;
        uint8_t ent[24];
        mm_put64(ent, s->slots[i].origin);
        mm_put64(ent + 8u, s->slots[i].generation);
        mm_put32(ent + 16u, s->slots[i].key_crc);
        mm_put32(ent + 20u, (uint32_t)s->slots[i].key_len);
        crc = mm_crc32(crc, ent, sizeof ent);
        crc = mm_crc32(crc, s->slots[i].key, s->slots[i].key_len);
        ok = fwrite(ent, 1u, sizeof ent, f) == sizeof ent &&
             fwrite(s->slots[i].key, 1u, s->slots[i].key_len, f) == s->slots[i].key_len;
    }
    uint8_t tail[4];
    mm_put32(tail, crc);
    if (ok) ok = fwrite(tail, 1u, sizeof tail, f) == sizeof tail && fflush(f) == 0;
    if (ok) {
        int rc;
        do { rc = fsync(fileno(f)); } while (rc < 0 && errno == EINTR);
        if (rc < 0) ok = false;
    }
    if (fclose(f) != 0) ok = false;
    if (ok && rename(tmp, dst) != 0) ok = false;
    if (!ok) {
        (void)unlink(tmp);
        return false;
    }
#ifndef ESP_PLATFORM
    if (!sync_dir(s->root_dir)) return false;
#endif
    return true;
}

static bool save_index(mm_custody_store *s)
{
    return save_index_filtered(s, false, SIZE_MAX);
}

static mm_journal_status open_slot_journal(mm_custody_store *s, custody_slot *slot, bool create)
{
    char path[CUSTODY_PATH_MAX];
    if (!slot_path(path, s->root_dir, slot->origin, slot->generation, slot->key_crc))
        return MM_JOURNAL_INVALID;
    mm_journal_config cfg = {
        .stream = {slot->origin, slot->generation, slot->key, slot->key_len},
        .mode = MM_JOURNAL_RECEIVER,
        .role = MM_CUSTODY,
        .issuer = s->opt.relay_id,
        .destination = s->opt.destination,
        .max_bytes = 0,
    };
    mm_journal_status st = mm_journal_open_volume_alloc(&slot->journal, path, &cfg,
                                                        &s->opt.volume, s->alloc, create);
    if (st == MM_JOURNAL_OK && s->opt.clock_fn)
        mm_journal_set_clock(slot->journal, s->opt.clock_fn, s->opt.clock_ctx);
    return st;
}

static mm_journal_status load_index(mm_custody_store *s)
{
    char path[CUSTODY_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", s->root_dir, CUSTODY_INDEX_FILE);
    if (n <= 0 || (size_t)n >= sizeof path) return MM_JOURNAL_INVALID;
    FILE *f = fopen(path, "rb");
    if (!f) return MM_JOURNAL_OK; /* Fresh custody directory. */

    uint8_t head[12];
    if (fread(head, 1u, sizeof head, f) != sizeof head || memcmp(head, "MMCI\x01\0\0\0", 8u) != 0) {
        fclose(f);
        return MM_JOURNAL_CORRUPT;
    }
    uint32_t count = mm_get32(head + 8u);
    if (count > s->opt.max_streams) { fclose(f); return MM_JOURNAL_CORRUPT; }
    uint32_t crc = mm_crc32(0u, head, sizeof head);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t ent[24];
        if (fread(ent, 1u, sizeof ent, f) != sizeof ent) { fclose(f); return MM_JOURNAL_CORRUPT; }
        custody_slot *slot = &s->slots[s->count];
        *slot = (custody_slot){0};
        slot->origin = mm_get64(ent);
        slot->generation = mm_get64(ent + 8u);
        slot->key_crc = mm_get32(ent + 16u);
        slot->key_len = mm_get32(ent + 20u);
        if (!slot->key_len || slot->key_len > MM_KEY_MAX ||
            fread(slot->key, 1u, slot->key_len, f) != slot->key_len) {
            fclose(f);
            return MM_JOURNAL_CORRUPT;
        }
        crc = mm_crc32(crc, ent, sizeof ent);
        crc = mm_crc32(crc, slot->key, slot->key_len);
        slot->last_used = ++s->use_clock;
        s->count++;
    }
    uint8_t tail[4];
    bool ok = fread(tail, 1u, sizeof tail, f) == sizeof tail && mm_get32(tail) == crc;
    fclose(f);
    if (!ok) return MM_JOURNAL_CORRUPT;

    for (size_t i = 0; i < s->count; i++) {
        mm_journal_status st = open_slot_journal(s, &s->slots[i], false);
        if (st != MM_JOURNAL_OK) return st;
    }
    return MM_JOURNAL_OK;
}

mm_journal_status mm_custody_open(mm_custody_store **out, const char *root_dir,
                                  const mm_custody_options *options)
{
    if (!out) return MM_JOURNAL_INVALID;
    *out = NULL;
    if (!root_dir || !options || !options->relay_id || !options->destination)
        return MM_JOURNAL_INVALID;
    const mm_allocator *alloc = options->allocator;
    mm_custody_store *s = mm_calloc(alloc, 1u, sizeof *s);
    if (!s) return MM_JOURNAL_NOMEM;
    s->opt = *options;
    s->alloc = alloc;
    if (!s->opt.max_streams) s->opt.max_streams = 16u;
    if (!s->opt.volume.segments) s->opt.volume.segments = 16u;
    if (!s->opt.volume.segment_bytes) s->opt.volume.segment_bytes = 4096u;
    s->opt.volume.retention = MM_KEEP_OLD;

    s->root_dir = mm_strdup(alloc, root_dir);
    s->slots = mm_calloc(alloc, s->opt.max_streams, sizeof(custody_slot));
    if (!s->root_dir || !s->slots) { mm_custody_close(s); return MM_JOURNAL_NOMEM; }

    mm_journal_status st = load_index(s);
    if (st != MM_JOURNAL_OK) { mm_custody_close(s); return st; }
    *out = s;
    return MM_JOURNAL_OK;
}

void mm_custody_close(mm_custody_store *s)
{
    if (!s) return;
    const mm_allocator *alloc = s->alloc;
    for (size_t i = 0; i < s->count; i++) mm_journal_close(s->slots[i].journal);
    mm_free(alloc, s->slots);
    mm_free(alloc, s->root_dir);
    mm_free(alloc, s);
}

static size_t find_slot_index(const mm_custody_store *s, uint64_t origin,
                              uint64_t generation, const char *key, size_t key_len)
{
    for (size_t i = 0; i < s->count; i++) {
        const custody_slot *sl = &s->slots[i];
        if (sl->origin == origin && sl->generation == generation &&
            sl->key_len == key_len && memcmp(sl->key, key, key_len) == 0)
            return i;
    }
    return SIZE_MAX;
}

static custody_slot *find_slot(mm_custody_store *s, const mm_stream *st)
{
    size_t idx = find_slot_index(s, st->origin, st->generation, st->key, st->key_len);
    return idx == SIZE_MAX ? NULL : &s->slots[idx];
}

static mm_journal_status remove_slot_at(mm_custody_store *s, size_t idx)
{
    if (!save_index_filtered(s, false, idx)) return MM_JOURNAL_IO;
    close_and_unlink_slot(s, &s->slots[idx]);
    if (idx + 1u < s->count) {
        memmove(&s->slots[idx], &s->slots[idx + 1u],
                (s->count - idx - 1u) * sizeof(custody_slot));
    }
    s->count--;
    return MM_JOURNAL_OK;
}

static custody_slot *find_slot_by_journal(mm_custody_store *s, const mm_journal *j)
{
    for (size_t i = 0; i < s->count; i++) {
        if (s->slots[i].journal == j) return &s->slots[i];
    }
    return NULL;
}

static bool has_path_collision(const mm_custody_store *s, uint64_t origin,
                               uint64_t generation, uint32_t key_crc)
{
    for (size_t i = 0; i < s->count; i++) {
        const custody_slot *sl = &s->slots[i];
        if (sl->origin == origin && sl->generation == generation && sl->key_crc == key_crc)
            return true;
    }
    return false;
}

static bool batch_bridges_gap(const uint8_t *records, size_t len,
                              uint64_t pfx, uint64_t gap_last)
{
    size_t off = 0u;
    while (off < len) {
        mm_record rec;
        size_t used = 0u;
        if (mm_record_decode(records + off, len - off, &rec, &used) != MM_OK)
            return false;
        if (rec.kind == MM_KIND_LOSS) {
            mm_loss loss;
            if (mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK &&
                loss.kind == MM_LOSS_EVICTED &&
                loss.first <= pfx + 1u && loss.last >= gap_last) {
                return true;
            }
        }
        off += used;
    }
    return false;
}

mm_journal_status mm_custody_receive(void *store_ctx, uint64_t authenticated_origin,
                                     const uint8_t *batch, size_t batch_len,
                                     uint8_t *reply, size_t reply_cap, size_t *reply_len)
{
    if (!reply_len) return MM_JOURNAL_INVALID;
    *reply_len = 0;
    mm_custody_store *s = store_ctx;
    if (!s || !batch || !reply) return MM_JOURNAL_INVALID;

    mm_v1_batch b;
    size_t hlen = 0;
    uint64_t first = 0, last = 0;
    if (mm_v1_batch_validate(batch, batch_len, &b, &hlen, &first, &last) != MM_OK ||
        b.destination != s->opt.destination)
        return MM_JOURNAL_INVALID;
    if (s->opt.authorize && !s->opt.authorize(s->opt.authorize_ctx, authenticated_origin, &b.stream))
        return MM_JOURNAL_CONFLICT;
    uint64_t expected_sender = b.hop_count ? b.hops[b.hop_count - 1u].node : b.stream.origin;
    if (authenticated_origin != expected_sender || b.hop_count >= MM_BATCH_MAX_HOPS)
        return MM_JOURNAL_INVALID;
    if (reply_cap < MM_RECEIPT_FIXED_SIZE + b.stream.key_len)
        return MM_JOURNAL_TOO_SMALL;
    if (b.count > 0u) {
        size_t seg_header = 28u + b.stream.key_len;
        if (s->opt.volume.segment_bytes < seg_header ||
            batch_len - hlen > (size_t)s->opt.volume.segment_bytes - seg_header)
            return MM_JOURNAL_TOO_SMALL;
        size_t off = hlen;
        while (off < batch_len) {
            mm_record rec;
            size_t used = 0;
            if (mm_record_decode(batch + off, batch_len - off, &rec, &used) != MM_OK)
                return MM_JOURNAL_INVALID;
            if (rec.kind == MM_KIND_LOSS) {
                mm_loss loss;
                if (mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) != MM_OK)
                    return MM_JOURNAL_INVALID;
            }
            off += used;
        }
    }

    custody_slot *slot = find_slot(s, &b.stream);
    if (!slot) {
        uint32_t key_crc = mm_crc32(0u, b.stream.key, b.stream.key_len);
        if (has_path_collision(s, b.stream.origin, b.stream.generation, key_crc))
            return MM_JOURNAL_CONFLICT;
        if (s->count >= s->opt.max_streams) {
            size_t victim = SIZE_MAX;
            for (size_t i = 0; i < s->count; i++) {
                if (!slot_is_drained(s, &s->slots[i])) continue;
                if (victim == SIZE_MAX || s->slots[i].last_used < s->slots[victim].last_used)
                    victim = i;
            }
            if (victim == SIZE_MAX) return MM_JOURNAL_FULL;
            mm_journal_status rm_st = remove_slot_at(s, victim);
            if (rm_st != MM_JOURNAL_OK) return rm_st;
        }
        slot = &s->slots[s->count];
        *slot = (custody_slot){
            .origin = b.stream.origin,
            .generation = b.stream.generation,
            .key_len = b.stream.key_len,
            .key_crc = key_crc,
            .last_used = ++s->use_clock,
        };
        memcpy(slot->key, b.stream.key, b.stream.key_len);
        char new_path[CUSTODY_PATH_MAX];
        bool has_npath = slot_path(new_path, s->root_dir, slot->origin,
                                   slot->generation, slot->key_crc);
        if (has_npath) (void)unlink(new_path);
        mm_journal_status st = open_slot_journal(s, slot, true);
        if (st != MM_JOURNAL_OK) return st;
        s->count++;
        if (!save_index(s)) {
            close_and_unlink_slot(s, slot);
            s->count--;
            return MM_JOURNAL_IO;
        }
    }
    if (b.count > 0u && !mm_journal_needs_reopen(slot->journal)) {
        uint64_t hi = mm_journal_high(slot->journal);
        uint64_t cf = mm_journal_confirmed(slot->journal);
        uint64_t pfx = mm_journal_prefix(slot->journal);
        if (first > 1u && (hi == 0u || (cf == hi && first - 1u > hi))) {
            mm_journal_status seed_st = mm_journal_seed_custody(slot->journal, first - 1u);
            if (seed_st != MM_JOURNAL_OK) return seed_st;
        } else if (cf < hi && first > 1u && first - 1u > pfx) {
            if (!batch_bridges_gap(batch + hlen, batch_len - hlen, pfx, first - 1u))
                return MM_JOURNAL_FULL;
        }
    }
    mm_journal_status st = mm_peer_receive(slot->journal, authenticated_origin, batch, batch_len,
                                           reply, reply_cap, reply_len);
    if (st == MM_JOURNAL_OK) slot->last_used = ++s->use_clock;
    return st;
}

mm_journal_status mm_custody_drain(mm_custody_store *s,
                                   mm_exchange_fn exchange, void *exchange_ctx,
                                   uint8_t *buf, size_t capacity,
                                   size_t max_batches_per_stream,
                                   mm_custody_drain_result *result)
{
    if (result) *result = (mm_custody_drain_result){0};
    if (!s || !exchange || !buf || !capacity) return MM_JOURNAL_INVALID;
    if (s->draining_journal != NULL) return MM_JOURNAL_BUSY;

    uint64_t epoch = ++s->drain_epoch;
    if (epoch == 0u) {
        for (size_t i = 0; i < s->count; i++) s->slots[i].drain_epoch = 0u;
        epoch = ++s->drain_epoch;
    }

    const size_t max_visits = (s->opt.max_streams <= SIZE_MAX / 2u)
                                  ? (s->opt.max_streams * 2u)
                                  : SIZE_MAX;
    mm_journal_status overall = MM_JOURNAL_OK;

    for (size_t visited = 0u; visited < max_visits; ) {
        custody_slot *slot = NULL;
        for (size_t i = 0; i < s->count; i++) {
            custody_slot *sl = &s->slots[i];
            if (sl->drain_epoch == epoch) continue;
            if (!sl->journal) continue;
            if (mm_journal_needs_reopen(sl->journal)) {
                sl->drain_epoch = epoch;
                if (overall == MM_JOURNAL_OK) overall = MM_JOURNAL_UNCERTAIN;
                continue;
            }
            if (mm_journal_confirmed(sl->journal) >= mm_journal_high(sl->journal)) continue;
            slot = sl;
            break;
        }
        if (!slot) break;

        slot->drain_epoch = epoch;
        visited++;
        mm_journal *j = slot->journal;
        uint64_t before = mm_journal_confirmed(j);
        s->draining_journal = j;

        mm_send_result sr = {0};
        mm_journal_status st = mm_send_window(j, s->opt.destination, exchange, exchange_ctx,
                                              buf, capacity, max_batches_per_stream, &sr);
        s->draining_journal = NULL;

        custody_slot *after_slot = find_slot_by_journal(s, j);
        if (after_slot && (sr.batches > 0u || sr.through > before))
            after_slot->last_used = ++s->use_clock;
        if (sr.through > before) {
            (void)mm_journal_reclaim(j);
            if (result) {
                result->streams_drained++;
                result->batches_sent += sr.batches;
                result->records_confirmed += (sr.through - before);
            }
        }
        if (st != MM_JOURNAL_OK && overall == MM_JOURNAL_OK) overall = st;
    }
    return overall;
}

size_t mm_custody_prune_drained(mm_custody_store *s)
{
    if (!s) return 0u;
    size_t drained = 0u;
    for (size_t i = 0; i < s->count; i++) {
        if (slot_is_drained(s, &s->slots[i])) drained++;
    }
    if (!drained) return 0u;
    if (!save_index_filtered(s, true, SIZE_MAX)) return 0u;

    size_t kept = 0u;
    size_t pruned = 0u;
    for (size_t i = 0; i < s->count; i++) {
        if (slot_is_drained(s, &s->slots[i])) {
            close_and_unlink_slot(s, &s->slots[i]);
            pruned++;
        } else {
            if (kept != i) s->slots[kept] = s->slots[i];
            kept++;
        }
    }
    s->count = kept;
    return pruned;
}

mm_journal_status mm_custody_drop(mm_custody_store *s, uint64_t origin,
                                  uint64_t generation, const char *key)
{
    if (!s || !origin || !generation || !key) return MM_JOURNAL_INVALID;
    size_t key_len = strlen(key);
    if (key_len == 0u || key_len > MM_KEY_MAX) return MM_JOURNAL_INVALID;

    size_t idx = find_slot_index(s, origin, generation, key, key_len);
    if (idx == SIZE_MAX) return MM_JOURNAL_NOT_FOUND;
    if (s->draining_journal && s->slots[idx].journal == s->draining_journal)
        return MM_JOURNAL_BUSY;
    return remove_slot_at(s, idx);
}

size_t mm_custody_stream_count(const mm_custody_store *s)
{
    return s ? s->count : 0u;
}

uint64_t mm_custody_pending_records(const mm_custody_store *s)
{
    if (!s) return 0u;
    uint64_t total = 0;
    for (size_t i = 0; i < s->count; i++) {
        uint64_t hi = mm_journal_high(s->slots[i].journal);
        uint64_t cf = mm_journal_confirmed(s->slots[i].journal);
        if (hi > cf) total += (hi - cf);
    }
    return total;
}
