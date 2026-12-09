// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L

#include "micromeerschaum/buffered.h"
#include "micromeerschaum/journal.h"
#include "micromeerschaum/mm.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/protocol.h"
#include "micromeerschaum/sender.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* GNU linker wrappers (-Wl,--wrap=opendir,stat,fopen,fread,fseek)
 * counting host VFS and stdio calls made by the journal. */
DIR *__real_opendir(const char *name);
int __real_stat(const char *path, struct stat *buf);
FILE *__real_fopen(const char *path, const char *mode);
size_t __real_fread(void *ptr, size_t size, size_t nmemb, FILE *stream);
int __real_fseek(FILE *stream, long offset, int whence);

DIR *__wrap_opendir(const char *name);
int __wrap_stat(const char *path, struct stat *buf);
FILE *__wrap_fopen(const char *path, const char *mode);
size_t __wrap_fread(void *ptr, size_t size, size_t nmemb, FILE *stream);
int __wrap_fseek(FILE *stream, long offset, int whence);

typedef struct {
    uint64_t opendir_calls;
    uint64_t stat_calls;
    uint64_t fopen_calls;
    uint64_t fopen_read_calls;
    uint64_t fread_calls;
    uint64_t fread_bytes;
    uint64_t fseek_calls;
} vfs_counts;

typedef struct {
    uint64_t calls;
    uint64_t last_fread_bytes;
    uint64_t max_bytes_between;
} yield_tracker;

static bool g_counting = false;
static vfs_counts g_counts = {0};

static void vfs_begin(void)
{
    g_counts = (vfs_counts){0};
    g_counting = true;
}

static vfs_counts vfs_end(void)
{
    g_counting = false;
    return g_counts;
}

static void yield_track_begin(yield_tracker *yt)
{
    *yt = (yield_tracker){
        .last_fread_bytes = g_counts.fread_bytes,
    };
}

static void yield_track_cb(void *ctx)
{
    yield_tracker *yt = ctx;
    yt->calls++;
    if (g_counting) {
        uint64_t db = g_counts.fread_bytes - yt->last_fread_bytes;
        if (db > yt->max_bytes_between) yt->max_bytes_between = db;
        yt->last_fread_bytes = g_counts.fread_bytes;
    }
}

static void yield_track_finish(yield_tracker *yt)
{
    uint64_t db = g_counts.fread_bytes - yt->last_fread_bytes;
    if (db > yt->max_bytes_between) yt->max_bytes_between = db;
}

DIR *__wrap_opendir(const char *name)
{
    if (g_counting) g_counts.opendir_calls++;
    return __real_opendir(name);
}

int __wrap_stat(const char *path, struct stat *buf)
{
    if (g_counting) g_counts.stat_calls++;
    return __real_stat(path, buf);
}

FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (g_counting) {
        g_counts.fopen_calls++;
        if (mode && mode[0] == 'r') g_counts.fopen_read_calls++;
    }
    return __real_fopen(path, mode);
}

size_t __wrap_fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    size_t got = __real_fread(ptr, size, nmemb, stream);
    if (g_counting) {
        g_counts.fread_calls++;
        g_counts.fread_bytes += (uint64_t)got * (uint64_t)size;
    }
    return got;
}

int __wrap_fseek(FILE *stream, long offset, int whence)
{
    if (g_counting) g_counts.fseek_calls++;
    return __real_fseek(stream, offset, whence);
}

#define CHECK(cond) do { if (!(cond)) { \
    g_counting = false; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    rc = 1; \
    goto cleanup; \
} } while (0)

#define TOTAL_SEGMENTS 2000u
#define SEG_BYTES_LIMIT (256u * 1024u)
#define SMALL_PAYLOAD_LEN 39u /* 32 B header + 39 B payload = 71 B record */
#define SMALL_RECORD_LEN (MM_RECORD_HEADER_SIZE + SMALL_PAYLOAD_LEN)
#define BATCH_CAP (128u * 1024u)
#define READER_RANGE_COUNT 1850u /* 1,850 * 71 B = 131,350 B (> 128 KiB) across 2 segments */
#define SEND_SEG_A_IDX 19u
#define SEND_SEG_B_IDX 20u
#define SEND_SEG_C_IDX 21u
#define BATCH_SEG_A_IDX 500u
#define BATCH_SEG_B_IDX 501u
#define READER_SEG_A_IDX 1000u
#define READER_SEG_B_IDX 1001u
#define RETIRE_INITIAL_SEGS 19u /* Segments 0..18 hold 10 records each (retired in step 5) */
#define RETIRE_SEG_RECORDS 10u
#define ROLLOVER_PAYLOAD_LEN 50000u /* 3 * 50,032 B = 150,096 B (> half of 256 KiB -> rolls every call) */

/* In-memory metadata store modeling device NVS persistence via public mm_meta_store. */
typedef struct {
    uint64_t floor, boot, sd_bad, acked;
    bool has_floor, has_boot, has_sd_bad, has_acked;
} mem_meta;

static bool meta_get_u64(void *ctx, const char *key, uint64_t *out)
{
    const mem_meta *m = ctx;
    if (!strcmp(key, "floor") && m->has_floor) { *out = m->floor; return true; }
    if (!strcmp(key, "boot") && m->has_boot) { *out = m->boot; return true; }
    if (!strcmp(key, "sd_bad") && m->has_sd_bad) { *out = m->sd_bad; return true; }
    if (!strcmp(key, "acked") && m->has_acked) { *out = m->acked; return true; }
    return false;
}

static bool meta_set_u64(void *ctx, const char *key, uint64_t value)
{
    mem_meta *m = ctx;
    if (!strcmp(key, "floor")) { m->floor = value; m->has_floor = true; return true; }
    if (!strcmp(key, "boot")) { m->boot = value; m->has_boot = true; return true; }
    if (!strcmp(key, "sd_bad")) { m->sd_bad = value; m->has_sd_bad = true; return true; }
    if (!strcmp(key, "acked")) { m->acked = value; m->has_acked = true; return true; }
    return false;
}

static bool meta_erase(void *ctx, const char *key)
{
    mem_meta *m = ctx;
    bool had = false;
    if (!strcmp(key, "floor")) { had = m->has_floor; m->has_floor = false; m->floor = 0; }
    else if (!strcmp(key, "boot")) { had = m->has_boot; m->has_boot = false; m->boot = 0; }
    else if (!strcmp(key, "sd_bad")) { had = m->has_sd_bad; m->has_sd_bad = false; m->sd_bad = 0; }
    else if (!strcmp(key, "acked")) { had = m->has_acked; m->has_acked = false; m->acked = 0; }
    return had;
}

typedef struct {
    int low_remaining;
} countdown_space;

static bool countdown_free_space(void *ctx, uint64_t *total, uint64_t *free_bytes)
{
    countdown_space *s = ctx;
    *total = 1000u;
    if (s->low_remaining > 0) {
        s->low_remaining--;
        *free_bytes = 100u; /* 10% < 25% */
    } else {
        *free_bytes = 800u; /* 80% >= 25% */
    }
    return true;
}

static void fill_small_payload(uint8_t out[SMALL_PAYLOAD_LEN], uint64_t seq)
{
    for (size_t i = 0; i < SMALL_PAYLOAD_LEN; i++) {
        out[i] = (uint8_t)((seq * 131u + (uint64_t)i * 17u + 0x29u) & 0xFFu);
    }
}

static bool verify_small_record(const uint8_t *buf, size_t len, uint64_t expected_seq)
{
    mm_record rec;
    size_t consumed = 0;
    if (len != SMALL_RECORD_LEN) return false;
    if (mm_record_decode(buf, len, &rec, &consumed) != MM_OK || consumed != len) return false;
    if (rec.kind != MM_KIND_DATA || rec.seq != expected_seq ||
        rec.mono_us != expected_seq * 1000u || rec.boot != 1u ||
        rec.len != SMALL_PAYLOAD_LEN) {
        return false;
    }
    uint8_t expected[SMALL_PAYLOAD_LEN];
    fill_small_payload(expected, expected_seq);
    return memcmp(rec.payload, expected, SMALL_PAYLOAD_LEN) == 0;
}

static bool seed_segment_file(const char *dir, const char *key, size_t key_len,
                              uint64_t first_seq, uint32_t record_count,
                              uint32_t payload_len, uint64_t *bytes_written_out)
{
    char path[320];
    int n = snprintf(path, sizeof path, "%s/%016" PRIx64 ".mms", dir, first_seq);
    if (n <= 0 || (size_t)n >= sizeof path) return false;

    uint8_t header[MM_SEGMENT_HEADER_MAX];
    size_t hlen = mm_segment_header(header, sizeof header, key, key_len, first_seq, 1u);
    if (!hlen) return false;

    FILE *f = __real_fopen(path, "wb");
    if (!f) return false;

    bool ok = (fwrite(header, 1u, hlen, f) == hlen);
    uint64_t written = (uint64_t)hlen;

    uint8_t *large_payload = NULL;
    if (ok && payload_len != SMALL_PAYLOAD_LEN) {
        large_payload = malloc(payload_len);
        if (!large_payload) ok = false;
    }

    uint8_t small_payload[SMALL_PAYLOAD_LEN];
    uint8_t rh[MM_RECORD_HEADER_SIZE];
    for (uint32_t i = 0; ok && i < record_count; i++) {
        uint64_t seq = first_seq + (uint64_t)i;
        const uint8_t *payload = small_payload;
        if (payload_len == SMALL_PAYLOAD_LEN) {
            fill_small_payload(small_payload, seq);
        } else {
            memset(large_payload, (int)((seq + 0x5Au) & 0xFFu), payload_len);
            payload = large_payload;
        }
        if (mm_record_header(rh, MM_KIND_DATA, seq, seq * 1000u, 1u, payload, payload_len) != MM_OK) {
            ok = false;
            break;
        }
        if (fwrite(rh, 1u, sizeof rh, f) != sizeof rh ||
            fwrite(payload, 1u, payload_len, f) != payload_len) {
            ok = false;
            break;
        }
        written += (uint64_t)(sizeof rh + payload_len);
    }

    free(large_payload);
    if (fclose(f) != 0) ok = false;
    if (ok && bytes_written_out) *bytes_written_out = written;
    return ok;
}

static void cleanup_dir(const char *dir)
{
    if (!dir || !dir[0]) return;
    g_counting = false;
    DIR *d = __real_opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char path[320];
            int n = snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            if (n > 0 && (size_t)n < sizeof path) unlink(path);
        }
        closedir(d);
    }
    rmdir(dir);
}

typedef struct {
    mm_journal *dest;
    uint64_t sender;
    size_t batch_count;
    size_t batch_bytes[4];
    uint32_t batch_records[4];
    uint64_t batch_first[4];
    uint64_t batch_last[4];
    vfs_counts batch_vfs[4];
    vfs_counts prev_snapshot;
    bool pause_counting;
} scale_exchange_ctx;

static mm_journal_status scale_exchange(void *ctx, const uint8_t *data, size_t len,
                                        uint8_t *reply, size_t cap, size_t *reply_len)
{
    scale_exchange_ctx *sc = ctx;
    bool was_counting = g_counting;
    if (sc->pause_counting) g_counting = false;
    if (sc->batch_count < 4u) {
        size_t idx = sc->batch_count;
        sc->batch_bytes[idx] = len;
        mm_v1_batch vb;
        size_t hdr = 0;
        uint64_t first = 0, last = 0;
        if (mm_v1_batch_validate(data, len, &vb, &hdr, &first, &last) == MM_OK) {
            sc->batch_records[idx] = vb.count;
            sc->batch_first[idx] = first;
            sc->batch_last[idx] = last;
        }
        if (was_counting) {
            sc->batch_vfs[idx].opendir_calls = g_counts.opendir_calls - sc->prev_snapshot.opendir_calls;
            sc->batch_vfs[idx].stat_calls = g_counts.stat_calls - sc->prev_snapshot.stat_calls;
            sc->batch_vfs[idx].fopen_calls = g_counts.fopen_calls - sc->prev_snapshot.fopen_calls;
            sc->batch_vfs[idx].fopen_read_calls = g_counts.fopen_read_calls - sc->prev_snapshot.fopen_read_calls;
            sc->prev_snapshot = g_counts;
        }
    }
    sc->batch_count++;
    mm_journal_status st = mm_peer_receive(sc->dest, sc->sender, data, len, reply, cap, reply_len);
    if (sc->pause_counting) g_counting = was_counting;
    return st;
}

static double elapsed_ms(struct timespec start, struct timespec end)
{
    return (double)(end.tv_sec - start.tv_sec) * 1000.0 +
           (double)(end.tv_nsec - start.tv_nsec) / 1e6;
}

int main(void)
{
    int rc = 0;
    char dir[128] = "/tmp/mm-multi-scale-XXXXXX";
    char dest_dir[128] = "";
    char cold_dir[128] = "";
    char med_dir[128] = "";
    mm_journal *j = NULL;
    mm_journal *dest = NULL;
    mm_journal *cold_j = NULL;
    mm_buffered_journal *bj = NULL;
    uint8_t *batch_buf = NULL;
    uint8_t *rollover_payload = NULL;
    uint8_t *ring_buf = NULL;

    struct timespec t_start, t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    CHECK(mkdtemp(dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    size_t key_len = strlen(key);
    mm_journal_config cfg = {
        .stream = {9001u, 1u, key, key_len},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545u,
        .destination = 5460545u,
    };

    /* Seed 2,000 valid .mms segments with contiguous sequence numbers:
     *   - Segments 0..18:   10 x 71 B records each (multi-record segments for retirement)
     *   - Segment 19:       1,000 x 71 B records (mm_send_window Batch 1 first segment)
     *   - Segment 20:       1,800 x 71 B records (mm_send_window Batch 1->2 spanning segment)
     *   - Segment 21:       1,500 x 71 B records (mm_send_window Batch 2 second segment)
     *   - Segment 500:      1,000 x 71 B records (direct Batch 1 first segment)
     *   - Segment 501:      2,800 x 71 B records (direct Batch 1 second segment + full Batch 2)
     *   - Segment 1000:     1,000 x 71 B records (128 KiB reader first segment)
     *   - Segment 1001:     1,000 x 71 B records (128 KiB reader second segment)
     *   - Segment 1999:     4 x 65,000 B records (~254 KiB, near 256 KiB rollover limit)
     *   - All other segs:   1 x 71 B record each. */
    uint64_t next_seq = 1u;
    uint64_t expected_total_bytes = 0;
    uint64_t send_seg_a_first = 0, send_seg_b_first = 0, send_seg_c_first = 0;
    uint64_t batch_seg_a_first = 0, batch_seg_b_first = 0;
    uint64_t reader_seg_a_first = 0, reader_seg_b_first = 0;
    uint64_t newest_seg_first = 0;
    uint64_t seg_firsts_head[RETIRE_INITIAL_SEGS + 1u] = {0};

    for (uint32_t idx = 0; idx < TOTAL_SEGMENTS; idx++) {
        uint32_t count = 1u;
        uint32_t plen = SMALL_PAYLOAD_LEN;
        if (idx < RETIRE_INITIAL_SEGS) {
            count = RETIRE_SEG_RECORDS;
        } else if (idx == SEND_SEG_A_IDX) {
            count = 1000u;
        } else if (idx == SEND_SEG_B_IDX) {
            count = 1800u;
        } else if (idx == SEND_SEG_C_IDX) {
            count = 1500u;
        } else if (idx == BATCH_SEG_A_IDX) {
            count = 1000u;
        } else if (idx == BATCH_SEG_B_IDX) {
            count = 2800u;
        } else if (idx == READER_SEG_A_IDX) {
            count = 1000u;
        } else if (idx == READER_SEG_B_IDX) {
            count = 1000u;
        } else if (idx == TOTAL_SEGMENTS - 1u) {
            count = 4u;
            plen = 65000u;
        }

        if (idx <= RETIRE_INITIAL_SEGS) seg_firsts_head[idx] = next_seq;
        if (idx == SEND_SEG_A_IDX) send_seg_a_first = next_seq;
        if (idx == SEND_SEG_B_IDX) send_seg_b_first = next_seq;
        if (idx == SEND_SEG_C_IDX) send_seg_c_first = next_seq;
        if (idx == BATCH_SEG_A_IDX) batch_seg_a_first = next_seq;
        if (idx == BATCH_SEG_B_IDX) batch_seg_b_first = next_seq;
        if (idx == READER_SEG_A_IDX) reader_seg_a_first = next_seq;
        if (idx == READER_SEG_B_IDX) reader_seg_b_first = next_seq;
        if (idx == TOTAL_SEGMENTS - 1u) newest_seg_first = next_seq;

        uint64_t seg_bytes = 0;
        CHECK(seed_segment_file(dir, key, key_len, next_seq, count, plen, &seg_bytes));
        expected_total_bytes += seg_bytes;
        next_seq += (uint64_t)count;
    }

    uint64_t expected_high = next_seq - 1u;
    uint64_t expected_next_seq = next_seq;

    mem_meta mstore = {0};
    mm_meta_store meta = {
        .get_u64 = meta_get_u64,
        .set_u64 = meta_set_u64,
        .erase = meta_erase,
        .ctx = &mstore,
    };
    countdown_space space = {.low_remaining = 0};
    mm_multi_options opt = {
        .media = {
            {
                .dir = dir,
                .segment_bytes = SEG_BYTES_LIMIT,
                .min_free_percent = 25u,
                .reclaim_confirmed = false,
                .expected = true,
                .card_id = mm_card_id(0x03, 0xCAFEBABEu, 0x1A2),
                .free_space = countdown_free_space,
                .ctx = &space,
            },
        },
        .medium_count = 1u,
        .meta = &meta,
        .emit_gap_loss = true,
    };

    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* 1) O(1) mm_journal_multi_stats: 0 opendir, 0 stat, 0 fopen. */
    mm_multi_stats st;
    vfs_begin();
    bool got_stats = mm_journal_multi_stats(j, &st);
    vfs_counts c_stats = vfs_end();
    CHECK(got_stats);
    CHECK(c_stats.opendir_calls == 0u);
    CHECK(c_stats.stat_calls == 0u);
    CHECK(c_stats.fopen_calls == 0u);
    CHECK(st.segment_count == TOTAL_SEGMENTS);
    CHECK(st.oldest_seq == 1u);
    CHECK(st.high == expected_high);
    CHECK(st.next_seq == expected_next_seq);
    CHECK(st.confirmed == 0u);
    CHECK(st.segment_bytes == 0u);

    /* 2) Explicit mm_journal_multi_usage: exact byte total & confirms wrappers intercept libc. */
    mm_multi_usage usage;
    vfs_begin();
    bool got_usage = mm_journal_multi_usage(j, 0u, &usage);
    vfs_counts c_usage = vfs_end();
    CHECK(got_usage);
    CHECK(c_usage.opendir_calls == 1u);
    CHECK(c_usage.stat_calls == TOTAL_SEGMENTS);
    CHECK(c_usage.fopen_calls == 0u);
    CHECK(usage.segment_count == TOTAL_SEGMENTS);
    CHECK(usage.segment_bytes == expected_total_bytes);
    CHECK(usage.oldest_seq == 1u);
    CHECK(usage.newest_seq == newest_seg_first);

    /* 3) 128 KiB ranged read via mm_journal_reader (~1,850 x 71 B records spanning 2 segments). */
    vfs_begin();
    mm_journal_reader reader;
    mm_journal_reader_init(&reader, j);
    uint8_t rec_buf[128];
    for (uint64_t i = 0; i < READER_RANGE_COUNT; i++) {
        uint64_t seq = reader_seg_a_first + i;
        size_t used = 0;
        mm_journal_status rst = mm_journal_reader_read(&reader, seq, rec_buf, sizeof rec_buf, &used);
        CHECK(rst == MM_JOURNAL_OK);
        CHECK(verify_small_record(rec_buf, used, seq));
    }
    mm_journal_reader_close(&reader);
    vfs_counts c_reader = vfs_end();
    CHECK(reader_seg_a_first + READER_RANGE_COUNT > reader_seg_b_first); /* spans both segments */
    CHECK(c_reader.opendir_calls <= 1u);
    CHECK(c_reader.stat_calls == 0u);
    CHECK(c_reader.fopen_calls <= 2u);

    /* 4) Two consecutive 128 KiB mm_peer_batch calls producing validated MMB1 wire batches. */
    batch_buf = malloc(BATCH_CAP);
    CHECK(batch_buf != NULL);

    /* Batch 1 spans segment 500 (1,000 records) and segment 501 (845 records). */
    size_t b1_used = 0;
    vfs_begin();
    mm_journal_status b1_st = mm_peer_batch(j, batch_seg_a_first - 1u, 4000u,
                                            batch_buf, BATCH_CAP, &b1_used);
    vfs_counts c_batch1 = vfs_end();
    CHECK(b1_st == MM_JOURNAL_OK);
    CHECK(c_batch1.opendir_calls <= 2u);
    CHECK(c_batch1.stat_calls == 0u);
    CHECK(c_batch1.fopen_calls <= 3u);

    mm_v1_batch v1_b1;
    size_t b1_hdr = 0;
    uint64_t b1_first = 0, b1_last = 0;
    CHECK(mm_v1_batch_validate(batch_buf, b1_used, &v1_b1, &b1_hdr, &b1_first, &b1_last) == MM_OK);
    CHECK(mm_stream_equal(&v1_b1.stream, &cfg.stream));
    CHECK(v1_b1.destination == cfg.destination);
    CHECK(v1_b1.count >= 1840u);
    CHECK(b1_first == batch_seg_a_first);
    CHECK(b1_last == b1_first + v1_b1.count - 1u);
    CHECK(b1_last >= batch_seg_b_first); /* crossed from seg 500 into seg 501 */
    {
        size_t off = b1_hdr;
        for (uint32_t i = 0; i < v1_b1.count; i++) {
            CHECK(off + SMALL_RECORD_LEN <= b1_used);
            CHECK(verify_small_record(batch_buf + off, SMALL_RECORD_LEN, b1_first + i));
            off += SMALL_RECORD_LEN;
        }
        CHECK(off == b1_used);
    }

    /* Batch 2 immediately continues at b1_last (another ~1,845 x 71 B records). */
    size_t b2_used = 0;
    vfs_begin();
    mm_journal_status b2_st = mm_peer_batch(j, b1_last, 4000u,
                                            batch_buf, BATCH_CAP, &b2_used);
    vfs_counts c_batch2 = vfs_end();
    CHECK(b2_st == MM_JOURNAL_OK);
    CHECK(c_batch2.opendir_calls <= 1u);
    CHECK(c_batch2.stat_calls == 0u);
    CHECK(c_batch2.fopen_calls <= 2u);

    mm_v1_batch v1_b2;
    size_t b2_hdr = 0;
    uint64_t b2_first = 0, b2_last = 0;
    CHECK(mm_v1_batch_validate(batch_buf, b2_used, &v1_b2, &b2_hdr, &b2_first, &b2_last) == MM_OK);
    CHECK(v1_b2.count >= 1840u);
    CHECK(b2_first == b1_last + 1u);
    CHECK(b2_last == b2_first + v1_b2.count - 1u);
    {
        size_t off = b2_hdr;
        for (uint32_t i = 0; i < v1_b2.count; i++) {
            CHECK(off + SMALL_RECORD_LEN <= b2_used);
            CHECK(verify_small_record(batch_buf + off, SMALL_RECORD_LEN, b2_first + i));
            off += SMALL_RECORD_LEN;
        }
        CHECK(off == b2_used);
    }

    /* 5) Rollover with retirement:
     *    (a) Retire 1 segment on a single rollover (cached in initial 16-entry window).
     *    (b) Retire 18 more consecutive segments across 18 rollovers (crosses 16-entry refill). */
    rollover_payload = malloc(ROLLOVER_PAYLOAD_LEN);
    CHECK(rollover_payload != NULL);
    memset(rollover_payload, 0xA5, ROLLOVER_PAYLOAD_LEN);
    mm_sample roll_rows[3] = {
        {.kind = MM_KIND_DATA, .mono_us = 9000000u, .boot = 2u, .payload = rollover_payload, .len = ROLLOVER_PAYLOAD_LEN},
        {.kind = MM_KIND_DATA, .mono_us = 9000100u, .boot = 2u, .payload = rollover_payload, .len = ROLLOVER_PAYLOAD_LEN},
        {.kind = MM_KIND_DATA, .mono_us = 9000200u, .boot = 2u, .payload = rollover_payload, .len = ROLLOVER_PAYLOAD_LEN},
    };

    /* 5a: Single rollover retiring segment 0 (seqs 1..10). */
    uint64_t roll_first = 0;
    space.low_remaining = 1;
    vfs_begin();
    mm_journal_status r1_st = mm_journal_append_group(j, roll_rows, 3u, &roll_first);
    vfs_counts c_retire1 = vfs_end();
    CHECK(r1_st == MM_JOURNAL_OK);
    CHECK(roll_first == expected_next_seq);
    CHECK(c_retire1.opendir_calls == 0u);
    CHECK(c_retire1.stat_calls == 0u);
    CHECK(c_retire1.fopen_calls == 1u);
    CHECK(c_retire1.fopen_read_calls == 0u);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.retired_segments == 1u);
    CHECK(st.segment_count == TOTAL_SEGMENTS);
    CHECK(st.oldest_seq == seg_firsts_head[1]);
    CHECK(st.high == roll_first + 3u); /* 3 data records + 1 MM_LOSS_EVICTED */

    /* Verify exact MM_LOSS_EVICTED coverage for segment 0 (1..10). */
    {
        uint64_t dstart = 0;
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK);
        CHECK(dstart == roll_first + 3u);
        size_t ev_len = 0;
        CHECK(mm_journal_read(j, dstart, rec_buf, sizeof rec_buf, &ev_len) == MM_JOURNAL_OK);
        mm_record ev_rec;
        size_t consumed = 0;
        mm_loss ev_loss;
        CHECK(mm_record_decode(rec_buf, ev_len, &ev_rec, &consumed) == MM_OK && ev_rec.kind == MM_KIND_LOSS);
        CHECK(mm_loss_decode(ev_rec.payload, ev_rec.len, ev_rec.seq, &ev_loss) == MM_OK);
        CHECK(ev_loss.kind == MM_LOSS_EVICTED);
        CHECK(ev_loss.first == 1u);
        CHECK(ev_loss.last == seg_firsts_head[1] - 1u);
        size_t dummy = 0;
        CHECK(mm_journal_read(j, 1u, rec_buf, sizeof rec_buf, &dummy) == MM_JOURNAL_NOT_FOUND);
        CHECK(mm_journal_read(j, seg_firsts_head[1] - 1u, rec_buf, sizeof rec_buf, &dummy) == MM_JOURNAL_NOT_FOUND);
        CHECK(mm_journal_read(j, seg_firsts_head[1], rec_buf, sizeof rec_buf, &dummy) == MM_JOURNAL_OK);
    }

    /* 5b: Retire 18 more consecutive segments (segments 1..18, crossing 16-entry cache refill). */
    vfs_counts c_retire18 = {0};
    uint64_t max_fopen_per_roll = 0;
    uint64_t last_evict_expected_seq = 0;
    for (uint32_t i = 0; i < 18u; i++) {
        uint64_t fseq = 0;
        space.low_remaining = 1;
        vfs_begin();
        mm_journal_status rst = mm_journal_append_group(j, roll_rows, 3u, &fseq);
        vfs_counts c_one = vfs_end();
        CHECK(rst == MM_JOURNAL_OK);
        CHECK(c_one.opendir_calls <= 1u);
        CHECK(c_one.stat_calls == 0u);
        CHECK(c_one.fopen_calls == 1u);
        CHECK(c_one.fopen_read_calls == 0u);
        c_retire18.opendir_calls += c_one.opendir_calls;
        c_retire18.stat_calls += c_one.stat_calls;
        c_retire18.fopen_calls += c_one.fopen_calls;
        c_retire18.fopen_read_calls += c_one.fopen_read_calls;
        if (c_one.fopen_calls > max_fopen_per_roll) max_fopen_per_roll = c_one.fopen_calls;
        last_evict_expected_seq = fseq + 3u;
    }
    CHECK(c_retire18.opendir_calls <= 2u);
    CHECK(c_retire18.stat_calls == 0u);
    CHECK(c_retire18.fopen_calls == 18u);
    CHECK(c_retire18.fopen_read_calls == 0u);
    CHECK(max_fopen_per_roll == 1u);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.retired_segments == 19u);
    CHECK(st.segment_count == TOTAL_SEGMENTS);
    CHECK(st.oldest_seq == seg_firsts_head[19]);
    CHECK(st.high == last_evict_expected_seq);

    /* Verify exact MM_LOSS_EVICTED coverage for all 19 retired segments (1..190). */
    {
        uint64_t dstart = 0;
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK);
        CHECK(dstart == last_evict_expected_seq);
        size_t ev_len = 0;
        CHECK(mm_journal_read(j, dstart, rec_buf, sizeof rec_buf, &ev_len) == MM_JOURNAL_OK);
        mm_record ev_rec;
        size_t consumed = 0;
        mm_loss ev_loss;
        CHECK(mm_record_decode(rec_buf, ev_len, &ev_rec, &consumed) == MM_OK && ev_rec.kind == MM_KIND_LOSS);
        CHECK(mm_loss_decode(ev_rec.payload, ev_rec.len, ev_rec.seq, &ev_loss) == MM_OK);
        CHECK(ev_loss.kind == MM_LOSS_EVICTED);
        CHECK(ev_loss.first == 1u);
        CHECK(ev_loss.last == seg_firsts_head[19] - 1u);
        size_t dummy = 0;
        CHECK(mm_journal_read(j, seg_firsts_head[19] - 1u, rec_buf, sizeof rec_buf, &dummy) == MM_JOURNAL_NOT_FOUND);
        CHECK(mm_journal_read(j, seg_firsts_head[19], rec_buf, sizeof rec_buf, &dummy) == MM_JOURNAL_OK);
    }

    /* 6) mm_buffered_flush over the 2,000-segment store (> 32 KiB spanning multiple 16 KiB chunks). */
    space.low_remaining = 0;
    const size_t ring_cap = 128u * 1024u;
    ring_buf = malloc(ring_cap);
    CHECK(ring_buf != NULL);
    mm_buffered_options bopt = {
        .ring_buf = ring_buf,
        .ring_capacity = ring_cap,
        .flush_interval_ms = 30000u,
        .high_water_percent = 90u,
        .missed_loss = MM_BUFFERED_LOSS_INHERIT,
    };
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    /* Append 1,600 x 71 B records = 113,600 B (> 32 KiB, 7 x 16 KiB chunks + 1 segment rollover). */
    const uint32_t buf_records = 1600u;
    uint64_t high_before_flush = mm_journal_high(j);
    uint8_t bpayload[SMALL_PAYLOAD_LEN];
    vfs_begin();
    for (uint32_t i = 0; i < buf_records; i++) {
        bool need_flush = false;
        uint64_t seq = high_before_flush + 1u + (uint64_t)i;
        fill_small_payload(bpayload, seq);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, seq * 1000u, 1u,
                                 bpayload, sizeof bpayload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    vfs_counts c_flush = vfs_end();
    CHECK(c_flush.opendir_calls == 0u);
    CHECK(c_flush.stat_calls == 0u);
    CHECK(c_flush.fopen_calls <= 1u);

    mm_buffered_stats bst;
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.appended_records == buf_records);
    CHECK(bst.flushed_records == buf_records);
    CHECK(bst.flushes >= 3u);
    CHECK(bst.ring_used == 0u);
    CHECK(bst.ring_drops == 0u);
    CHECK(bst.flush_errors == 0u);
    CHECK(mm_journal_high(j) == high_before_flush + (uint64_t)buf_records);
    {
        size_t got_len = 0;
        CHECK(mm_journal_read(j, high_before_flush + 1u, rec_buf, sizeof rec_buf, &got_len) == MM_JOURNAL_OK);
        CHECK(verify_small_record(rec_buf, got_len, high_before_flush + 1u));
        CHECK(mm_journal_read(j, high_before_flush + (uint64_t)buf_records,
                              rec_buf, sizeof rec_buf, &got_len) == MM_JOURNAL_OK);
        CHECK(verify_small_record(rec_buf, got_len, high_before_flush + (uint64_t)buf_records));
    }

    /* 7) Two-batch (2 x 128 KiB) mm_send_window drain into a receiver journal over the
     *    2,000+ segment store, with both consecutive batches spanning segment boundaries
     *    (seg 19 -> seg 20 -> seg 21). */
    {
        char dest_tmpl[128] = "/tmp/mm-multi-scale-dest-XXXXXX";
        CHECK(mkdtemp(dest_tmpl) != NULL);
        memcpy(dest_dir, dest_tmpl, sizeof dest_dir);
    }
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);

    /* First deliver the eviction record covering retired seqs 1..190 so confirmed == 190
     * and the receiver's contiguous prefix aligns cleanly at send_seg_a_first - 1. */
    scale_exchange_ctx warm_ctx = {.dest = dest, .sender = cfg.stream.origin, .pause_counting = false};
    mm_send_result warm_sr = {0};
    CHECK(mm_send_window(j, cfg.issuer, scale_exchange, &warm_ctx,
                         batch_buf, BATCH_CAP, 1u, &warm_sr) == MM_JOURNAL_OK);
    CHECK(warm_sr.batches == 1u);
    CHECK(warm_sr.through == send_seg_a_first - 1u);
    CHECK(mm_journal_confirmed(j) == send_seg_a_first - 1u);
    CHECK(mm_journal_prefix(dest) == send_seg_a_first - 1u);

    /* Measure the 2-batch (2 x 128 KiB) mm_send_window drain (counting origin VFS only). */
    scale_exchange_ctx send_ctx = {.dest = dest, .sender = cfg.stream.origin, .pause_counting = true};
    mm_send_result send_sr = {0};
    vfs_begin();
    mm_journal_status sw_st = mm_send_window(j, cfg.issuer, scale_exchange, &send_ctx,
                                             batch_buf, BATCH_CAP, 2u, &send_sr);
    vfs_counts c_send_win = vfs_end();
    CHECK(sw_st == MM_JOURNAL_OK);
    CHECK(send_sr.batches == 2u && send_ctx.batch_count == 2u);
    CHECK(send_ctx.batch_records[0] >= 1840u && send_ctx.batch_records[1] >= 1840u);
    CHECK(send_ctx.batch_first[0] == send_seg_a_first);
    CHECK(send_ctx.batch_last[0] >= send_seg_b_first); /* Batch 1 crossed seg 19 -> seg 20 */
    CHECK(send_ctx.batch_first[1] == send_ctx.batch_last[0] + 1u);
    CHECK(send_ctx.batch_last[1] >= send_seg_c_first); /* Batch 2 crossed seg 20 -> seg 21 */
    CHECK(send_sr.through == send_ctx.batch_last[1]);
    CHECK(mm_journal_confirmed(j) == send_sr.through);
    CHECK(mm_journal_prefix(dest) == send_sr.through);
    CHECK(send_ctx.batch_vfs[0].opendir_calls <= 2u);
    CHECK(send_ctx.batch_vfs[0].stat_calls == 0u);
    CHECK(send_ctx.batch_vfs[0].fopen_calls <= 3u);
    CHECK(send_ctx.batch_vfs[1].opendir_calls <= 1u);
    CHECK(send_ctx.batch_vfs[1].stat_calls == 0u);
    CHECK(send_ctx.batch_vfs[1].fopen_calls <= 3u);
    CHECK(c_send_win.opendir_calls <= 3u);
    CHECK(c_send_win.stat_calls == 0u);
    CHECK(c_send_win.fopen_calls <= 6u);
    {
        const uint64_t check_seqs[] = {
            send_seg_a_first,
            send_seg_b_first - 1u,
            send_seg_b_first,
            send_ctx.batch_last[0],
            send_ctx.batch_first[1],
            send_seg_c_first - 1u,
            send_seg_c_first,
            send_sr.through,
        };
        for (size_t i = 0; i < sizeof check_seqs / sizeof check_seqs[0]; i++) {
            size_t got_len = 0;
            CHECK(mm_journal_read(dest, check_seqs[i], rec_buf, sizeof rec_buf, &got_len) == MM_JOURNAL_OK);
            CHECK(verify_small_record(rec_buf, got_len, check_seqs[i]));
        }
    }

    /* 8) Cold seek over ~11,000 small records (7 B payloads) in one segment:
     *    proves bulk scanning (fread count O(bytes / buf), near-zero fseek) and
     *    verifies the cooperative yield callback interval bound. */
    vfs_counts c_cold_probe = {0}, c_cold_read = {0}, c_med_probe = {0};
    yield_tracker yt_cold_probe = {0}, yt_cold_read = {0}, yt_med_probe = {0}, yt_cross_seg = {0};
    {
        char cold_tmpl[128] = "/tmp/mm-multi-cold-XXXXXX";
        CHECK(mkdtemp(cold_tmpl) != NULL);
        memcpy(cold_dir, cold_tmpl, sizeof cold_dir);

        const char *cold_key = "device\x1fsensor\x1fsmall";
        mm_journal_config cold_cfg = {
            .stream = {9002u, 1u, cold_key, strlen(cold_key)},
            .mode = MM_JOURNAL_ORIGIN,
            .role = MM_DESTINATION,
            .issuer = 5460545u,
            .destination = 5460545u,
        };
        const uint32_t total_small = 11000u;
        const uint32_t tiny_len = 7u;
        const uint64_t seek_target = 10900u;

        mm_multi_options cold_opt = {
            .media = {
                {.dir = cold_dir, .segment_bytes = 512u * 1024u, .expected = true},
            },
            .medium_count = 1u,
            .yield_fn = yield_track_cb,
            .yield_ctx = &yt_cold_probe,
        };
        CHECK(mm_journal_open_multi(&cold_j, &cold_cfg, &cold_opt) == MM_JOURNAL_OK);

        /* Write 11,000 small 7-byte records through the public API in 500-record groups. */
        uint8_t payloads[500][7];
        mm_sample rows[500];
        for (uint32_t base = 0; base < total_small; base += 500u) {
            uint32_t n = (total_small - base < 500u) ? (total_small - base) : 500u;
            for (uint32_t i = 0; i < n; i++) {
                uint64_t seq = (uint64_t)(base + i + 1u);
                for (size_t b = 0; b < tiny_len; b++)
                    payloads[i][b] = (uint8_t)((seq * 37u + b * 13u) & 0xFFu);
                rows[i] = (mm_sample){
                    .kind = MM_KIND_DATA,
                    .mono_us = seq * 100u,
                    .boot = 1u,
                    .payload = payloads[i],
                    .len = tiny_len,
                };
            }
            uint64_t first = 0;
            CHECK(mm_journal_append_group(cold_j, rows, n, &first) == MM_JOURNAL_OK);
            CHECK(first == (uint64_t)(base + 1u));
        }
        mm_multi_stats cst;
        CHECK(mm_journal_multi_stats(cold_j, &cst));
        CHECK(cst.segment_count == 1u && cst.high == total_small);
        mm_journal_close(cold_j);
        cold_j = NULL;

        /* Reopen cold (simulating reboot) and probe near the end of the segment. */
        CHECK(mm_journal_open_multi(&cold_j, &cold_cfg, &cold_opt) == MM_JOURNAL_OK);
        uint64_t found_seq = 0;
        vfs_begin();
        yield_track_begin(&yt_cold_probe);
        mm_journal_status p_st = mm_journal_delivery_start(cold_j, seek_target, &found_seq);
        yield_track_finish(&yt_cold_probe);
        c_cold_probe = vfs_end();
        CHECK(p_st == MM_JOURNAL_OK && found_seq == seek_target);
        /* 10,900 * 39 B ~= 425 KiB -> ~105 x 4 KiB reads, far below 11,000 per-record calls. */
        CHECK(c_cold_probe.fread_calls > 0u && c_cold_probe.fread_calls <= 200u);
        CHECK(c_cold_probe.fseek_calls <= 4u);
        CHECK(yt_cold_probe.calls >= (seek_target - 1u) / MM_MULTI_YIELD_RECORDS);
        CHECK((seek_target - 1u) / yt_cold_probe.calls <= MM_MULTI_YIELD_RECORDS);
        CHECK(yt_cold_probe.max_bytes_between <= MM_MULTI_YIELD_BYTES);

        /* Follow the cold probe with sequential reader reads through the end of the segment. */
        mm_journal_reader cold_r;
        mm_journal_reader_init(&cold_r, cold_j);
        for (uint64_t s = seek_target; s <= total_small; s++) {
            size_t got_len = 0;
            CHECK(mm_journal_reader_read(&cold_r, s, rec_buf, sizeof rec_buf, &got_len) == MM_JOURNAL_OK);
            mm_record dec;
            size_t consumed = 0;
            CHECK(mm_record_decode(rec_buf, got_len, &dec, &consumed) == MM_OK && consumed == got_len);
            CHECK(dec.seq == s && dec.len == tiny_len);
            for (size_t b = 0; b < tiny_len; b++)
                CHECK(((const uint8_t *)dec.payload)[b] == (uint8_t)((s * 37u + b * 13u) & 0xFFu));
        }
        mm_journal_reader_close(&cold_r);
        mm_journal_close(cold_j);
        cold_j = NULL;

        /* Reopen cold again and measure direct cold mm_journal_read near the end. */
        cold_opt.yield_ctx = &yt_cold_read;
        CHECK(mm_journal_open_multi(&cold_j, &cold_cfg, &cold_opt) == MM_JOURNAL_OK);
        size_t cold_len = 0;
        vfs_begin();
        yield_track_begin(&yt_cold_read);
        mm_journal_status r_st = mm_journal_read(cold_j, seek_target + 50u,
                                                 rec_buf, sizeof rec_buf, &cold_len);
        yield_track_finish(&yt_cold_read);
        c_cold_read = vfs_end();
        CHECK(r_st == MM_JOURNAL_OK);
        CHECK(c_cold_read.fread_calls > 0u && c_cold_read.fread_calls <= 200u);
        CHECK(c_cold_read.fseek_calls <= 4u);
        CHECK(yt_cold_read.calls >= (seek_target + 49u) / MM_MULTI_YIELD_RECORDS);
        CHECK((seek_target + 49u) / yt_cold_read.calls <= MM_MULTI_YIELD_RECORDS);
        CHECK(yt_cold_read.max_bytes_between <= MM_MULTI_YIELD_BYTES);
        mm_record dec;
        size_t consumed = 0;
        CHECK(mm_record_decode(rec_buf, cold_len, &dec, &consumed) == MM_OK &&
              dec.seq == seek_target + 50u && dec.len == tiny_len);
        mm_journal_close(cold_j);
        cold_j = NULL;

        /* Medium-payload (~415 B record: 32 B header + 383 B payload) cold seek exercises
         * header-straddle refills and enforces strict <= MM_MULTI_YIELD_BYTES between yields. */
        char med_tmpl[128] = "/tmp/mm-multi-med-XXXXXX";
        CHECK(mkdtemp(med_tmpl) != NULL);
        memcpy(med_dir, med_tmpl, sizeof med_dir);

        const uint32_t med_records = 500u;
        const uint32_t med_plen = 383u; /* 32 + 383 = 415 B/record (~39 records per 16 KiB) */
        const uint64_t med_target = 480u;
        mm_multi_options med_opt = {
            .media = {
                {.dir = med_dir, .segment_bytes = 256u * 1024u, .expected = true},
            },
            .medium_count = 1u,
            .yield_fn = yield_track_cb,
            .yield_ctx = &yt_med_probe,
        };
        CHECK(mm_journal_open_multi(&cold_j, &cold_cfg, &med_opt) == MM_JOURNAL_OK);
        uint8_t med_payload[383];
        for (uint32_t i = 0; i < med_records; i++) {
            uint64_t seq = (uint64_t)(i + 1u);
            memset(med_payload, (int)((seq * 19u) & 0xFFu), sizeof med_payload);
            uint64_t out_seq = 0;
            CHECK(mm_journal_append(cold_j, MM_KIND_DATA, seq * 100u, 1u,
                                    med_payload, med_plen, &out_seq) == MM_JOURNAL_OK);
            CHECK(out_seq == seq);
        }
        mm_journal_close(cold_j);
        cold_j = NULL;

        CHECK(mm_journal_open_multi(&cold_j, &cold_cfg, &med_opt) == MM_JOURNAL_OK);
        uint64_t med_found = 0;
        vfs_begin();
        yield_track_begin(&yt_med_probe);
        mm_journal_status mp_st = mm_journal_delivery_start(cold_j, med_target, &med_found);
        yield_track_finish(&yt_med_probe);
        c_med_probe = vfs_end();
        CHECK(mp_st == MM_JOURNAL_OK && med_found == med_target);
        CHECK(c_med_probe.fread_calls > 0u && c_med_probe.fread_calls <= 64u);
        CHECK(c_med_probe.fseek_calls == 0u);
        CHECK(yt_med_probe.calls >= (med_target * (MM_RECORD_HEADER_SIZE + med_plen)) / MM_MULTI_YIELD_BYTES);
        CHECK((med_target - 1u) / yt_med_probe.calls <= MM_MULTI_YIELD_RECORDS);
        CHECK(yt_med_probe.max_bytes_between <= MM_MULTI_YIELD_BYTES);
        mm_journal_close(cold_j);
        cold_j = NULL;

        /* Also verify yield callback fires during probe_next across the 2,000-segment store. */
        mm_multi_options probe_opt = opt;
        probe_opt.yield_fn = yield_track_cb;
        probe_opt.yield_ctx = &yt_cross_seg;
        mm_journal_close(j);
        j = NULL;
        CHECK(mm_journal_open_multi(&j, &cfg, &probe_opt) == MM_JOURNAL_OK);
        uint64_t next_found = 0;
        vfs_begin();
        yield_track_begin(&yt_cross_seg);
        CHECK(mm_journal_next(j, reader_seg_a_first + 500u, &next_found) == MM_JOURNAL_OK);
        yield_track_finish(&yt_cross_seg);
        (void)vfs_end();
        CHECK(next_found == reader_seg_a_first + 500u);
        CHECK(yt_cross_seg.calls > 0u);
        CHECK(yt_cross_seg.max_bytes_between <= MM_MULTI_YIELD_BYTES);

        /* Cold read of a 65,000 B record (matched-record tail >> 4 KiB scan_buf) must
         * stream in <= 4 KiB chunks so bytes read between yields stay <= MM_MULTI_YIELD_BYTES. */
        yield_tracker yt_big_tail = {0};
        probe_opt.yield_ctx = &yt_big_tail;
        mm_journal_close(j);
        j = NULL;
        CHECK(mm_journal_open_multi(&j, &cfg, &probe_opt) == MM_JOURNAL_OK);
        mm_journal_reader big_r;
        mm_journal_reader_init(&big_r, j);
        size_t big_got = 0;
        vfs_begin();
        yield_track_begin(&yt_big_tail);
        CHECK(mm_journal_reader_read(&big_r, newest_seg_first, batch_buf, BATCH_CAP, &big_got) == MM_JOURNAL_OK);
        CHECK(mm_journal_reader_read(&big_r, newest_seg_first + 1u, batch_buf, BATCH_CAP, &big_got) == MM_JOURNAL_OK);
        yield_track_finish(&yt_big_tail);
        (void)vfs_end();
        mm_journal_reader_close(&big_r);
        CHECK(big_got == MM_RECORD_HEADER_SIZE + 65000u);
        CHECK(yt_big_tail.calls >= 7u);
        CHECK(yt_big_tail.max_bytes_between <= MM_MULTI_YIELD_BYTES);
    }

    clock_gettime(CLOCK_MONOTONIC, &t_end);
    printf("test_multi_scale (N=%u segments, %.1f ms):\n"
           "  stats:        opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 "\n"
           "  usage:        opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " bytes=%" PRIu64 "\n"
           "  reader 128K:  opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " records=%u\n"
           "  batch1 128K:  opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " records=%" PRIu32 "\n"
           "  batch2 128K:  opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " records=%" PRIu32 "\n"
           "  retire 1:     opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " fopen_r=%" PRIu64 "\n"
           "  retire 18:    opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " (max/roll=%" PRIu64 ") fopen_r=%" PRIu64 "\n"
           "  buf_flush:    opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " chunks=%" PRIu64 "\n"
           "  send_win 2x:  opendir=%" PRIu64 " stat=%" PRIu64 " fopen=%" PRIu64 " records=%" PRIu32 "+%" PRIu32 "\n"
           "  cold_probe:   fread=%" PRIu64 " fseek=%" PRIu64 " yields=%" PRIu64 " max_b=%" PRIu64 "\n"
           "  cold_read:    fread=%" PRIu64 " fseek=%" PRIu64 " yields=%" PRIu64 " max_b=%" PRIu64 "\n"
           "  med_probe:    fread=%" PRIu64 " fseek=%" PRIu64 " yields=%" PRIu64 " max_b=%" PRIu64 "\n",
           TOTAL_SEGMENTS, elapsed_ms(t_start, t_end),
           c_stats.opendir_calls, c_stats.stat_calls, c_stats.fopen_calls,
           c_usage.opendir_calls, c_usage.stat_calls, c_usage.fopen_calls, usage.segment_bytes,
           c_reader.opendir_calls, c_reader.stat_calls, c_reader.fopen_calls, READER_RANGE_COUNT,
           c_batch1.opendir_calls, c_batch1.stat_calls, c_batch1.fopen_calls, v1_b1.count,
           c_batch2.opendir_calls, c_batch2.stat_calls, c_batch2.fopen_calls, v1_b2.count,
           c_retire1.opendir_calls, c_retire1.stat_calls, c_retire1.fopen_calls, c_retire1.fopen_read_calls,
           c_retire18.opendir_calls, c_retire18.stat_calls, c_retire18.fopen_calls,
           max_fopen_per_roll, c_retire18.fopen_read_calls,
           c_flush.opendir_calls, c_flush.stat_calls, c_flush.fopen_calls, bst.flushes,
           c_send_win.opendir_calls, c_send_win.stat_calls, c_send_win.fopen_calls,
           send_ctx.batch_records[0], send_ctx.batch_records[1],
           c_cold_probe.fread_calls, c_cold_probe.fseek_calls, yt_cold_probe.calls, yt_cold_probe.max_bytes_between,
           c_cold_read.fread_calls, c_cold_read.fseek_calls, yt_cold_read.calls, yt_cold_read.max_bytes_between,
           c_med_probe.fread_calls, c_med_probe.fseek_calls, yt_med_probe.calls, yt_med_probe.max_bytes_between);

cleanup:
    g_counting = false;
    mm_buffered_close(bj);
    mm_journal_close(cold_j);
    mm_journal_close(dest);
    mm_journal_close(j);
    free(ring_buf);
    free(rollover_payload);
    free(batch_buf);
    cleanup_dir(med_dir);
    cleanup_dir(cold_dir);
    cleanup_dir(dest_dir);
    cleanup_dir(dir);
    return rc;
}
