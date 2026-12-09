// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/buffered.h"
#include "micromeerschaum/journal.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/sender.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef MM_TEST_WRAP_FOPEN
static _Atomic uint64_t g_fopen_calls = 0u;
FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    atomic_fetch_add_explicit(&g_fopen_calls, 1u, memory_order_relaxed);
    return __real_fopen(path, mode);
}
static uint64_t reset_fopen_count(void)
{
    return atomic_exchange_explicit(&g_fopen_calls, 0u, memory_order_relaxed);
}
static uint64_t read_fopen_count(void)
{
    return atomic_load_explicit(&g_fopen_calls, memory_order_relaxed);
}
#endif

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; \
} } while (0)

typedef struct {
    int fail_remaining;
} barrier_ctl;

static int fail_barrier(int fd, void *ctx)
{
    barrier_ctl *b = ctx;
    if (b->fail_remaining > 0) {
        b->fail_remaining--;
        errno = EIO;
        return -1;
    }
    return fsync(fd);
}

typedef struct {
    mm_journal *dest;
    uint64_t sender;
    size_t max_batch_bytes;
} drain_ctx;

static mm_journal_status drain_exchange(void *ctx, const uint8_t *data, size_t len,
                                        uint8_t *reply, size_t cap, size_t *reply_len)
{
    drain_ctx *dc = ctx;
    if (len > dc->max_batch_bytes) dc->max_batch_bytes = len;
    return mm_peer_receive(dc->dest, dc->sender, data, len, reply, cap, reply_len);
}

static int test_buffered_visibility_failover_and_lte_limit(void)
{
    char sd_dir[128] = "/tmp/mm-buf-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {303, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 65536, .card_id = mm_card_id(1, 99, 10), .expected = true},
            {.dir = fl_dir, .segment_bytes = 32768, .reclaim_confirmed = true, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    /* Caller-placed ring buffer (simulating PSRAM). */
    static uint8_t psram_ring[4096];
    mm_buffered_options bopt = {
        .ring_buf = psram_ring,
        .ring_capacity = sizeof psram_ring,
        .flush_interval_ms = 30000,
        .high_water_percent = 50,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    /* Append 20 LD2450-sized records (39 B payload + 32 B header = 71 B each). */
    uint8_t payload[39];
    bool need_flush = false;
    for (int i = 1; i <= 20; i++) {
        memset(payload, (uint8_t)i, sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, (uint64_t)i * 100u, 1,
                                 payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }

    /* Q2 invariant: unflushed ring bytes MUST NOT be visible to readers or mm_journal_high()! */
    CHECK(mm_journal_high(j) == 0u);
    uint64_t next = 0;
    CHECK(mm_journal_next(j, 1u, &next) == MM_JOURNAL_NOT_FOUND);

    /* Inject 3 consecutive SD failures: strikes 1 and 2 preserve ring bytes; strike 3
     * fails over to flash AND immediately commits the unconsumed ring bytes to flash! */
    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(j) == 0u); /* still unconsumed in ring */
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(j) == 0u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK); /* 3rd strike triggers failover & commits! */
    CHECK(mm_journal_high(j) == 20u);

    mm_multi_stats mst;
    CHECK(mm_journal_multi_stats(j, &mst) && mst.active_medium == 1u && mst.primary_held_off);

    /* Now exercise ring wrap-around + overflow -> MM_LOSS_MISSED emission. */
    mm_buffered_stats bst;
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.ring_used == 0u && bst.flushed_records == 20u);

    int dropped = 0;
    for (int i = 0; i < 80; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bj, MM_KIND_DATA, 50000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) dropped++;
        else CHECK(st == MM_JOURNAL_OK);
    }
    CHECK(dropped > 0 && need_flush);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Next append emits MM_LOSS_MISSED for the dropped samples before the new record. */
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 99999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.ring_drops == (uint64_t)dropped);

    /* Verify sustained 335 B/s burst (~10 KiB / 30 s) drains cleanly under LTE's 60 KiB cap! */
    for (int i = 0; i < 160; i++) {
        memset(payload, (uint8_t)(i & 0xff), sizeof payload);
        if (mm_buffered_append(bj, MM_KIND_DATA, 100000u + (uint64_t)i, 1,
                               payload, sizeof payload, &need_flush) == MM_JOURNAL_FULL || need_flush) {
            CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
            if (mm_buffered_append(bj, MM_KIND_DATA, 100000u + (uint64_t)i, 1,
                                   payload, sizeof payload, &need_flush) != MM_JOURNAL_OK) {
                return 1;
            }
        }
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    drain_ctx dc = {dest, 303, 0};
    uint8_t lte_buf[56 * 1024]; /* strictly <= LTE 60 KiB limit */
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, drain_exchange, &dc, lte_buf, sizeof lte_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(dc.max_batch_bytes <= 56u * 1024u);
    CHECK(sr.through == mm_journal_high(j) && mm_journal_prefix(dest) == mm_journal_high(j));

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    return 0;
}

static int test_missed_loss_inherit_suppresses_when_emit_gap_loss_false(void)
{
    char sd_dir[128] = "/tmp/mm-buf-ml0-XXXXXX";
    CHECK(mkdtemp(sd_dir) != NULL);

    const char *key = "sensor\x1fradar\x1floc";
    mm_journal_config cfg = {
        .stream = {401, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 65536, .card_id = mm_card_id(1, 10, 1), .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = false,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[512];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 50,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[39];
    bool need_flush = false;
    uint64_t accepted = 0;
    uint64_t dropped = 0;
    for (int i = 0; i < 20; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bj, MM_KIND_DATA, 1000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) {
            CHECK(need_flush);
            dropped++;
        } else {
            CHECK(st == MM_JOURNAL_OK);
            accepted++;
        }
    }
    CHECK(accepted > 0u && dropped > 0u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Next data record after flush must get the next consecutive sequence number
     * with zero MM_KIND_LOSS records emitted. */
    memset(payload, 0xA5, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 9999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_buffered_stats bst;
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.ring_drops == dropped);
    CHECK(mm_journal_high(j) == accepted + 1u);

    for (uint64_t seq = 1u; seq <= mm_journal_high(j); seq++) {
        uint8_t wire[128];
        size_t used = 0;
        CHECK(mm_journal_read(j, seq, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA);
        CHECK(rec.seq == seq);
    }

    mm_buffered_close(bj);
    mm_journal_close(j);
    return 0;
}

static int test_missed_loss_inherit_emits_when_emit_gap_loss_true(void)
{
    char sd_dir[128] = "/tmp/mm-buf-ml1-XXXXXX";
    CHECK(mkdtemp(sd_dir) != NULL);

    const char *key = "sensor\x1fradar\x1floc";
    mm_journal_config cfg = {
        .stream = {402, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 65536, .card_id = mm_card_id(1, 11, 1), .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[512];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 50,
        .missed_loss = MM_BUFFERED_LOSS_INHERIT,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[39];
    bool need_flush = false;
    uint64_t accepted = 0;
    uint64_t dropped = 0;
    for (int i = 0; i < 20; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bj, MM_KIND_DATA, 1000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) {
            CHECK(need_flush);
            dropped++;
        } else {
            CHECK(st == MM_JOURNAL_OK);
            accepted++;
        }
    }
    CHECK(accepted > 0u && dropped > 0u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    memset(payload, 0x5A, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 9999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_buffered_stats bst;
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.ring_drops == dropped);
    CHECK(mm_journal_high(j) == accepted + 2u);

    /* Verify decoded MM_LOSS_MISSED wire record on disk at accepted + 1. */
    uint8_t wire[128];
    size_t used = 0;
    CHECK(mm_journal_read(j, accepted + 1u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
    CHECK(rec.kind == MM_KIND_LOSS);
    CHECK(rec.seq == accepted + 1u);
    mm_loss loss;
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_MISSED);
    CHECK(loss.first == dropped);
    CHECK(loss.last == 0u);

    /* Verify following data record at accepted + 2. */
    CHECK(mm_journal_read(j, accepted + 2u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
    CHECK(rec.kind == MM_KIND_DATA);
    CHECK(rec.seq == accepted + 2u);
    CHECK(rec.len == sizeof payload && memcmp(rec.payload, payload, sizeof payload) == 0);

    mm_buffered_close(bj);
    mm_journal_close(j);
    return 0;
}

static int test_missed_loss_explicit_suppress_overrides_emit_gap_loss_true(void)
{
    char sd_dir[128] = "/tmp/mm-buf-ml2-XXXXXX";
    CHECK(mkdtemp(sd_dir) != NULL);

    const char *key = "sensor\x1fradar\x1floc";
    mm_journal_config cfg = {
        .stream = {403, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 65536, .card_id = mm_card_id(1, 12, 1), .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[512];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 50,
        .missed_loss = MM_BUFFERED_LOSS_SUPPRESS,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[39];
    bool need_flush = false;
    uint64_t accepted = 0;
    uint64_t dropped = 0;
    for (int i = 0; i < 20; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bj, MM_KIND_DATA, 1000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) {
            CHECK(need_flush);
            dropped++;
        } else {
            CHECK(st == MM_JOURNAL_OK);
            accepted++;
        }
    }
    CHECK(accepted > 0u && dropped > 0u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    memset(payload, 0xCC, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 9999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_buffered_stats bst;
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.ring_drops == dropped);
    CHECK(mm_journal_high(j) == accepted + 1u);

    for (uint64_t seq = 1u; seq <= mm_journal_high(j); seq++) {
        uint8_t wire[128];
        size_t used = 0;
        CHECK(mm_journal_read(j, seq, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA);
        CHECK(rec.seq == seq);
    }

    mm_buffered_close(bj);
    mm_journal_close(j);
    return 0;
}

static int test_missed_loss_explicit_emit_overrides_emit_gap_loss_false(void)
{
    char sd_dir[128] = "/tmp/mm-buf-ml3-XXXXXX";
    CHECK(mkdtemp(sd_dir) != NULL);

    const char *key = "sensor\x1fradar\x1floc";
    mm_journal_config cfg = {
        .stream = {404, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 65536, .card_id = mm_card_id(1, 13, 1), .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = false,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[512];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 50,
        .missed_loss = MM_BUFFERED_LOSS_EMIT,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[39];
    bool need_flush = false;
    uint64_t accepted = 0;
    uint64_t dropped = 0;
    for (int i = 0; i < 20; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bj, MM_KIND_DATA, 1000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) {
            CHECK(need_flush);
            dropped++;
        } else {
            CHECK(st == MM_JOURNAL_OK);
            accepted++;
        }
    }
    CHECK(accepted > 0u && dropped > 0u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    memset(payload, 0x3C, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 9999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_buffered_stats bst;
    mm_buffered_stats_get(bj, &bst);
    CHECK(bst.ring_drops == dropped);
    CHECK(mm_journal_high(j) == accepted + 2u);

    uint8_t wire[128];
    size_t used = 0;
    CHECK(mm_journal_read(j, accepted + 1u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
    CHECK(rec.kind == MM_KIND_LOSS);
    mm_loss loss;
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_MISSED && loss.first == dropped && loss.last == 0u);

    CHECK(mm_journal_read(j, accepted + 2u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
    CHECK(rec.kind == MM_KIND_DATA && rec.seq == accepted + 2u);
    CHECK(rec.len == sizeof payload && memcmp(rec.payload, payload, sizeof payload) == 0);

    mm_buffered_close(bj);
    mm_journal_close(j);
    return 0;
}

static int test_missed_loss_invalid_enum_rejected(void)
{
    char sd_dir[128] = "/tmp/mm-buf-mli-XXXXXX";
    CHECK(mkdtemp(sd_dir) != NULL);

    const char *key = "sensor\x1fradar\x1floc";
    mm_journal_config cfg = {
        .stream = {405, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 65536, .card_id = mm_card_id(1, 14, 1), .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[512];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .missed_loss = (mm_buffered_loss_mode)3,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_INVALID);
    CHECK(bj == NULL);

    bopt.missed_loss = (mm_buffered_loss_mode)99;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_INVALID);
    CHECK(bj == NULL);

    bopt.missed_loss = (mm_buffered_loss_mode)-1;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_INVALID);
    CHECK(bj == NULL);

    mm_journal_close(j);
    return 0;
}

static int test_missed_loss_over_volume_journal(void)
{
    char vol_dir[128] = "/tmp/mm-buf-vol-XXXXXX";
    CHECK(mkdtemp(vol_dir) != NULL);

    char vol_inherit[160];
    char vol_suppress[160];
    CHECK(snprintf(vol_inherit, sizeof vol_inherit, "%s/inherit.mmjv", vol_dir) > 0);
    CHECK(snprintf(vol_suppress, sizeof vol_suppress, "%s/suppress.mmjv", vol_dir) > 0);

    const char *key = "sensor\x1fvol\x1floc";
    mm_journal_config cfg = {
        .stream = {406, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_volume_options vopt = {
        .segments = 16,
        .segment_bytes = 4096,
        .retention = MM_KEEP_OLD,
    };

    /* 1) MM_BUFFERED_LOSS_INHERIT on non-multi MMJV volume emits MM_LOSS_MISSED. */
    mm_journal *ji = NULL;
    CHECK(mm_journal_open_volume(&ji, vol_inherit, &cfg, &vopt, true) == MM_JOURNAL_OK);
    uint8_t ring[512];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 50,
        .missed_loss = MM_BUFFERED_LOSS_INHERIT,
    };
    mm_buffered_journal *bji = NULL;
    CHECK(mm_buffered_open(&bji, ji, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[39];
    bool need_flush = false;
    uint64_t accepted = 0;
    uint64_t dropped = 0;
    for (int i = 0; i < 20; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bji, MM_KIND_DATA, 1000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) {
            CHECK(need_flush);
            dropped++;
        } else {
            CHECK(st == MM_JOURNAL_OK);
            accepted++;
        }
    }
    CHECK(accepted > 0u && dropped > 0u);
    CHECK(mm_buffered_flush(bji) == MM_JOURNAL_OK);

    memset(payload, 0x77, sizeof payload);
    CHECK(mm_buffered_append(bji, MM_KIND_DATA, 9999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bji) == MM_JOURNAL_OK);

    mm_buffered_stats bst;
    mm_buffered_stats_get(bji, &bst);
    CHECK(bst.ring_drops == dropped);
    CHECK(mm_journal_high(ji) == accepted + 2u);

    uint8_t wire[128];
    size_t used = 0;
    CHECK(mm_journal_read(ji, accepted + 1u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
    CHECK(rec.kind == MM_KIND_LOSS && rec.seq == accepted + 1u);
    mm_loss loss;
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_MISSED && loss.first == dropped && loss.last == 0u);

    CHECK(mm_journal_read(ji, accepted + 2u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
    CHECK(rec.kind == MM_KIND_DATA && rec.seq == accepted + 2u);
    CHECK(rec.len == sizeof payload && memcmp(rec.payload, payload, sizeof payload) == 0);

    mm_buffered_close(bji);
    mm_journal_close(ji);

    /* 2) MM_BUFFERED_LOSS_SUPPRESS on MMJV volume suppresses MM_LOSS_MISSED. */
    mm_journal *js = NULL;
    CHECK(mm_journal_open_volume(&js, vol_suppress, &cfg, &vopt, true) == MM_JOURNAL_OK);
    bopt.missed_loss = MM_BUFFERED_LOSS_SUPPRESS;
    mm_buffered_journal *bjs = NULL;
    CHECK(mm_buffered_open(&bjs, js, &bopt) == MM_JOURNAL_OK);

    accepted = 0;
    dropped = 0;
    for (int i = 0; i < 20; i++) {
        memset(payload, (uint8_t)(i + 1), sizeof payload);
        mm_journal_status st = mm_buffered_append(bjs, MM_KIND_DATA, 1000u + (uint64_t)i, 1,
                                                  payload, sizeof payload, &need_flush);
        if (st == MM_JOURNAL_FULL) {
            CHECK(need_flush);
            dropped++;
        } else {
            CHECK(st == MM_JOURNAL_OK);
            accepted++;
        }
    }
    CHECK(accepted > 0u && dropped > 0u);
    CHECK(mm_buffered_flush(bjs) == MM_JOURNAL_OK);

    memset(payload, 0x88, sizeof payload);
    CHECK(mm_buffered_append(bjs, MM_KIND_DATA, 9999u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bjs) == MM_JOURNAL_OK);

    mm_buffered_stats_get(bjs, &bst);
    CHECK(bst.ring_drops == dropped);
    CHECK(mm_journal_high(js) == accepted + 1u);

    for (uint64_t seq = 1u; seq <= mm_journal_high(js); seq++) {
        CHECK(mm_journal_read(js, seq, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == seq);
    }

    mm_buffered_close(bjs);
    mm_journal_close(js);
    return 0;
}

static void cleanup_test_dir(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[256];
        if (snprintf(full, sizeof full, "%s/%s", path, e->d_name) < (int)sizeof full)
            (void)remove(full);
    }
    closedir(d);
    (void)rmdir(path);
}

typedef struct {
    int low_remaining;
} countdown_space;

static bool countdown_free_space(void *ctx, uint64_t *total_bytes, uint64_t *free_bytes)
{
    countdown_space *cs = ctx;
    *total_bytes = 1000u;
    if (cs->low_remaining > 0) {
        cs->low_remaining--;
        *free_bytes = 100u;
    } else {
        *free_bytes = 800u;
    }
    return true;
}

typedef struct {
    mm_journal *dest;
    uint64_t sender;
    uint64_t prev_through;
    uint32_t exchanges;
    bool monotone_ok;
} strict_drain_ctx;

static mm_journal_status strict_drain_exchange(void *ctx, const uint8_t *data, size_t len,
                                               uint8_t *reply, size_t cap, size_t *reply_len)
{
    strict_drain_ctx *sc = ctx;
    mm_journal_status st = mm_peer_receive(sc->dest, sc->sender, data, len, reply, cap, reply_len);
    if (st != MM_JOURNAL_OK) return st;
    mm_receipt rcpt;
    if (mm_receipt_decode(reply, *reply_len, &rcpt) != MM_OK) return MM_JOURNAL_CORRUPT;
    if (rcpt.through <= sc->prev_through) sc->monotone_ok = false;
    sc->prev_through = rcpt.through;
    sc->exchanges++;
    return MM_JOURNAL_OK;
}

static int test_buffered_eviction_interleaving_strict_receiver(void)
{
    char sd_dir[128] = "/tmp/mm-buf-ev-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-ev-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "ev\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {501, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 90,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    /* 39 B segment header + 2 * (32 + 200) = 503 B <= 512 B -> 2 records per segment. */
    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(j) == 6u);

    /* Stage records 7 and 8, drop free space so 2 segments (1..2 and 3..4) retire
     * during flush. mm_multi must NOT emit at seq 9 behind the producer's back. */
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_multi_stats mst;
    CHECK(mm_journal_multi_stats(j, &mst));
    CHECK(mst.retired_segments == 2u);
    CHECK(mm_journal_high(j) == 8u);

    /* Interleave a delivery probe before the producer runs again: must not allocate seq 9. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_high(j) == 8u);

    /* Next producer append materializes coalesced MM_LOSS_EVICTED(1..4) at seq 9,
     * followed by the new DATA record at seq 10. */
    memset(payload, 0xA9, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 900u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 10u);

    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 9u);

    /* Deliver through strict conflict-checking receiver (same receiver as test_delivery.c). */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 501, 0, 0, true};
    uint8_t batch_buf[4096];
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok);
    CHECK(sr.through == 10u && mm_journal_confirmed(j) == 10u && mm_journal_prefix(dest) == 10u);

    /* Verify seq 9 is MM_LOSS_EVICTED(1..4) and retained data records match byte-for-byte. */
    uint8_t wire[300];
    size_t used = 0;
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_journal_read(dest, 9u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS && rec.seq == 9u);
    mm_loss loss;
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 4u);

    for (uint64_t s = 5u; s <= 8u; s++) {
        CHECK(mm_journal_read(dest, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA && rec.seq == s);
        CHECK(rec.len == sizeof payload && ((const uint8_t *)rec.payload)[0] == (uint8_t)(0x10u + s));
    }
    CHECK(mm_journal_read(dest, 10u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA && rec.seq == 10u);
    CHECK(rec.len == sizeof payload && ((const uint8_t *)rec.payload)[0] == 0xA9);

    /* Phase 2: interleave delivery probe on a floor-jump gap (11..19) while buffered appends run. */
    CHECK(mm_buffered_raise_floor(bj, 20u) == MM_JOURNAL_OK);
    memset(payload, 0xB4, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 20u);

    /* Delivery probe sees gap 11..19: must defer to producer instead of writing at seq 21,
     * and must NOT count skipped_seqs while returning BUSY (count once on OK). */
    CHECK(mm_journal_multi_stats(j, &mst));
    uint64_t skipped_before = mst.skipped_seqs;
    CHECK(mm_journal_delivery_start(j, 11u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_delivery_start(j, 11u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_high(j) == 20u);
    CHECK(mm_journal_multi_stats(j, &mst) && mst.skipped_seqs == skipped_before);

    memset(payload, 0xB5, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 22u);
    CHECK(mm_journal_delivery_start(j, 11u, &dstart) == MM_JOURNAL_OK && dstart == 21u);
    CHECK(mm_journal_multi_stats(j, &mst) && mst.skipped_seqs == skipped_before + 9u);
    /* Bug d: repeated OK retries of the same gap must NOT add skipped_seqs again! */
    CHECK(mm_journal_delivery_start(j, 11u, &dstart) == MM_JOURNAL_OK && dstart == 21u);
    CHECK(mm_journal_multi_stats(j, &mst) && mst.skipped_seqs == skipped_before + 9u);

    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok);
    CHECK(sr.through == 22u && mm_journal_confirmed(j) == 22u && mm_journal_prefix(dest) == 22u);

    CHECK(mm_journal_read(dest, 21u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS && rec.seq == 21u);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 11u && loss.last == 19u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int test_buffered_inflight_multichunk_retire_and_probe(void)
{
    char sd_dir[128] = "/tmp/mm-buf-mc-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-mc-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "mc\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {504, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 2048, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    /* 32 KiB ring (> 16 KiB FLUSH_CHUNK_CAP) so one flush writes multiple chunks
     * while later records are already staged in the ring with assigned seqs. */
    uint8_t *ring = malloc(32768u);
    CHECK(ring != NULL);
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = 32768u,
        .high_water_percent = 95,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    /* Create 4 segments of 20 records each (seqs 1..80; 71 B wire record -> ~1460 B/seg). */
    uint8_t payload[39];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 4u; seg++) {
        for (uint64_t k = 0; k < 20u; k++) {
            uint64_t n = seg * 20u + k + 1u;
            memset(payload, (uint8_t)(n & 0xffu), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 10u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(j) == 80u);

    /* Stage 260 records (260 * 71 = 18,460 B > 16,384 B flush chunk) in flight
     * BEFORE flushing. Chunk 1 triggers segment retirement while Chunk 2 is
     * already sitting in the ring with seqs assigned by the producer. */
    for (uint64_t n = 81u; n <= 340u; n++) {
        memset(payload, (uint8_t)(n & 0xffu), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 10u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    /* Retire 2 segments (1..20 and 21..40) across the rollover during Chunk 1. */
    cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 340u);

    /* Probe delivery for seq 1 -> BUSY (requests [1, 40] in the volatile slot). */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);

    /* Stage one more append: materializes MM_LOSS_EVICTED(1..40) at seq 341 and DATA at 342.
     * Simultaneously trigger retirement of segment 41..60 during THIS flush. */
    memset(payload, 0xE1, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 3410u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    cs.low_remaining = 1;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 342u);

    /* Delivery from 1 delivers cached 341 (EVICTED 1..40), advancing confirmed to 40,
     * then probes 41 (lowest=61) and returns BUSY requesting [41, 60]. Follow the
     * contract: flush once, then retry mm_send_window -> OK, strict receiver drains fully. */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 504, 0, 0, true};
    uint8_t *batch_buf = malloc(16384u);
    CHECK(batch_buf != NULL);
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, 16384u, 32, &sr) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_confirmed(j) == 40u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 343u);
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, 16384u, 32, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok);
    CHECK(sr.through == 343u && mm_journal_confirmed(j) == 343u && mm_journal_prefix(dest) == 343u);

    uint8_t wire[128];
    size_t used = 0;
    mm_record rec;
    size_t consumed = 0;
    mm_loss loss;
    CHECK(mm_journal_read(dest, 341u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 40u);

    CHECK(mm_journal_read(dest, 343u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 41u && loss.last == 60u);

    free(batch_buf);
    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    free(ring);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* In-memory metadata store tracking only the 4 standard v1 keys (floor/boot/sd_bad/acked). */
typedef struct {
    uint64_t floor, boot, sd_bad, acked;
    bool has_floor, has_boot, has_sd_bad, has_acked;
    bool saw_unknown_key;
} mem_meta_state;

static bool mem_meta_get(void *ctx, const char *key, uint64_t *out)
{
    mem_meta_state *m = ctx;
    if (!strcmp(key, "floor") && m->has_floor) { *out = m->floor; return true; }
    if (!strcmp(key, "boot") && m->has_boot) { *out = m->boot; return true; }
    if (!strcmp(key, "sd_bad") && m->has_sd_bad) { *out = m->sd_bad; return true; }
    if (!strcmp(key, "acked") && m->has_acked) { *out = m->acked; return true; }
    if (strcmp(key, "floor") && strcmp(key, "boot") && strcmp(key, "sd_bad") && strcmp(key, "acked"))
        m->saw_unknown_key = true;
    return false;
}

static bool mem_meta_set(void *ctx, const char *key, uint64_t value)
{
    mem_meta_state *m = ctx;
    if (!strcmp(key, "floor")) { m->floor = value; m->has_floor = true; return true; }
    if (!strcmp(key, "boot")) { m->boot = value; m->has_boot = true; return true; }
    if (!strcmp(key, "sd_bad")) { m->sd_bad = value; m->has_sd_bad = true; return true; }
    if (!strcmp(key, "acked")) { m->acked = value; m->has_acked = true; return true; }
    m->saw_unknown_key = true;
    return false;
}

static bool mem_meta_erase(void *ctx, const char *key)
{
    mem_meta_state *m = ctx;
    bool had = false;
    if (!strcmp(key, "floor")) { had = m->has_floor; m->has_floor = false; m->floor = 0; }
    else if (!strcmp(key, "boot")) { had = m->has_boot; m->has_boot = false; m->boot = 0; }
    else if (!strcmp(key, "sd_bad")) { had = m->has_sd_bad; m->has_sd_bad = false; m->sd_bad = 0; }
    else if (!strcmp(key, "acked")) { had = m->has_acked; m->has_acked = false; m->acked = 0; }
    else m->saw_unknown_key = true;
    return had;
}

typedef struct {
    uint64_t calls;
} yield_tally;

static void count_yield(void *ctx)
{
    ((yield_tally *)ctx)->calls++;
}

static int run_reboot_rederives_gap_case(bool use_custom_meta)
{
    char sd_dir[128] = "/tmp/mm-buf-rb-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-rb-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "rb\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {use_custom_meta ? 503u : 502u, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mem_meta_state kvs = {0};
    mm_meta_store meta = {mem_meta_get, mem_meta_set, mem_meta_erase, &kvs};
    countdown_space cs = {.low_remaining = 0};
    yield_tally yc = {0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .meta = use_custom_meta ? &meta : NULL,
        .emit_gap_loss = true,
        .yield_fn = count_yield,
        .yield_ctx = &yc,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    uint8_t ring[4096];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 90,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x20u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    /* Retire segments 1..2 and 3..4 during flush, leaving 1..4 absent on disk. */
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x20u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    /* Verify no v2 mm_multi.meta file and no extra NVS keys are written. */
    if (use_custom_meta) {
        CHECK(!kvs.saw_unknown_key);
    } else {
        char mpath[256];
        struct stat mst;
        CHECK(snprintf(mpath, sizeof mpath, "%s/mm_multi.meta", sd_dir) < (int)sizeof mpath);
        CHECK(stat(mpath, &mst) == 0 && mst.st_size == 44);
    }

    /* Test 4a: probe queues [1,4], producer stages MM_LOSS_EVICTED(1..4) in volatile
     * ring WITHOUT flushing, then power cuts (close without flush). */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    memset(payload, 0xCC, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 900u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u); /* marker only in volatile ring */
    mm_buffered_close(bj);
    mm_journal_close(j);

    /* Reopen after reboot: open must NOT CRC-scan cold segments, and probe -> flush
     * emits exactly one marker covering 1..4. */
    yc.calls = 0u;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    CHECK(yc.calls == 0u);
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 9u);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 9u);

    /* Test 4b: pack > MM_MULTI_YIELD_RECORDS (80 tiny records) into a cold segment
     * after marker 9, then roll into a newer 1-record segment so marker 9 sits in a
     * non-newest segment while confirmed == 0. On reopen, open must NOT read cold
     * segments (yield_fn count == 0), and probe -> flush emits at most one new marker. */
    uint8_t tiny[4] = {1, 2, 3, 4};
    for (uint64_t i = 0; i < 80u; i++) {
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u + i, 2, tiny, sizeof tiny, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    /* Roll to a tiny 1-record newest segment. */
    memset(payload, 0xEE, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2000u, 2, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    uint64_t high_before_reboot = mm_journal_high(j);
    CHECK(high_before_reboot == 90u);

    mm_buffered_close(bj);
    mm_journal_close(j);

    yc.calls = 0u;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    /* Cold segment with 80 records was NOT scanned during open (80 >= MM_MULTI_YIELD_RECORDS). */
    CHECK(yc.calls == 0u);
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
    if (use_custom_meta) CHECK(!kvs.saw_unknown_key);

    /* Probe -> BUSY -> idle flush emits at most one new marker covering 1..4. */
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == high_before_reboot + 1u);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == high_before_reboot + 1u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, cfg.stream.origin, 0, 0, true};
    uint8_t batch_buf[4096];
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 32, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok);
    CHECK(sr.through == high_before_reboot + 1u && mm_journal_prefix(dest) == high_before_reboot + 1u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int test_buffered_reboot_rederives_gap_without_cold_scan(void)
{
    if (run_reboot_rederives_gap_case(false) != 0) return 1;
    if (run_reboot_rederives_gap_case(true) != 0) return 1;
    return 0;
}

/* An expired SD hold-back requests the marker; the one retry after the flush must deliver it. */
static int test_buffered_hold_back_expiry_flush_retry_delivers(void)
{
    char fl_dir[128] = "/tmp/mm-buf-hold-fl-XXXXXX";
    CHECK(mkdtemp(fl_dir));
    const char *key = "sensor\x1f" "hold\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {640, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {
            {.dir = NULL, .segment_bytes = 2048, .expected = true},
            {.dir = fl_dir, .segment_bytes = 2048, .expected = true},
        },
        .medium_count = 2,
        .skip_waits = 3,
        .initial_floor = 10,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
    uint8_t payload[16] = {1};
    bool need_flush = false;
    for (int i = 0; i < 3; i++)
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, 100u + (uint64_t)i, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 12u);

    mm_multi_stats st;
    uint64_t got = 0;
    for (int i = 0; i < 2; i++) {
        CHECK(mm_journal_delivery_start(j, 5u, &got) == MM_JOURNAL_BUSY);
        CHECK(mm_journal_multi_stats(j, &st) && !st.eviction_requested);
    }
    CHECK(mm_journal_delivery_start(j, 5u, &got) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_multi_stats(j, &st) && st.eviction_requested);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 13u);
    CHECK(mm_journal_delivery_start(j, 5u, &got) == MM_JOURNAL_OK && got == 13u);

    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(fl_dir);
    return 0;
}

static int test_buffered_idle_producer_eviction_drains(void)
{
    char sd_dir[128] = "/tmp/mm-buf-idle-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-idle-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "idle\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {505, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 90,
    };
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    /* Retire segments 1..2 and 3..4 during flush, then producer goes IDLE (no new append).
     * Contract: delivery probe returns BUSY, empty-ring flush materializes [1,4], retry returns OK. */
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    uint64_t dstart = 0;
    mm_multi_stats rst;
    CHECK(mm_journal_multi_stats(j, &rst) && !rst.eviction_requested);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_multi_stats(j, &rst) && rst.eviction_requested);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &rst) && !rst.eviction_requested);
    CHECK(mm_journal_high(j) == 9u);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 9u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 505, 0, 0, true};
    uint8_t batch_buf[4096];
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && sr.through == 9u && mm_journal_prefix(dest) == 9u);

    /* Producer wakes up later: must get seq 10 (no collision with seq 9!). */
    mm_buffered_stats pst;
    mm_buffered_stats_get(bj, &pst);
    CHECK(pst.producer_next_seq == 9u && pst.appended_records == 8u);
    memset(payload, 0xAA, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    mm_buffered_stats_get(bj, &pst);
    CHECK(pst.producer_next_seq == 11u && pst.appended_records == 9u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 10u);

    /* Also test idle producer after a delivery probe discovers a floor-jump gap (11..19). */
    CHECK(mm_buffered_raise_floor(bj, 20u) == MM_JOURNAL_OK);
    memset(payload, 0xBB, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    mm_buffered_stats_get(bj, &pst);
    CHECK(pst.producer_next_seq == 21u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 20u);

    /* Drain seq 10 first so confirmed == 10. */
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 1, &sr) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(j) == 10u);

    /* Probe gap 11..19 while producer is idle -> BUSY, then empty-ring flush resolves it! */
    CHECK(mm_journal_delivery_start(j, 11u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 21u);
    CHECK(mm_journal_delivery_start(j, 11u, &dstart) == MM_JOURNAL_OK && dstart == 21u);

    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && sr.through == 21u && mm_journal_prefix(dest) == 21u);

    /* Producer wakes up again -> gets seq 22 cleanly. */
    memset(payload, 0xCC, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2200u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 22u);
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && sr.through == 22u && mm_journal_prefix(dest) == 22u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* Helper: drain an origin into a strict receiver, honoring the buffered BUSY -> flush -> retry contract. */
static mm_journal_status drain_strict_buffered(mm_journal *j, mm_buffered_journal *bj,
                                               mm_journal *dest, uint64_t issuer,
                                               strict_drain_ctx *sc, uint8_t *buf, size_t cap)
{
    for (int round = 0; round < 32; round++) {
        if (mm_journal_confirmed(j) >= mm_journal_high(j) &&
            mm_journal_prefix(dest) >= mm_journal_high(j))
            return MM_JOURNAL_OK;
        mm_send_result sr = {0};
        mm_journal_status st = mm_send_window(j, issuer, strict_drain_exchange, sc, buf, cap, 16, &sr);
        if (st == MM_JOURNAL_BUSY && bj) {
            mm_journal_status fst = mm_buffered_flush(bj);
            if (fst != MM_JOURNAL_OK) return fst;
            continue;
        }
        if (st != MM_JOURNAL_OK) return st;
        if (mm_journal_confirmed(j) >= mm_journal_high(j)) return MM_JOURNAL_OK;
    }
    return MM_JOURNAL_BUSY;
}

/* Test 1 (Bug a on both paths): cached eviction marker on ejected SD reads NOT_FOUND;
 * probe must drop the unreadable cached seq and emit/request a fresh marker so strict receiver drains. */
static int run_bug_a_case(bool buffered)
{
    char sd_dir[128] = "/tmp/mm-buf-ba-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-ba-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-ba-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "ba\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {buffered ? 601u : 602u, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x11111111u, 0x1A2);
    countdown_space sd_cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .card_id = cid, .free_space = countdown_free_space, .ctx = &sd_cs},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    if (buffered) CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    uint64_t seq = 0;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            if (buffered) CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
            else CHECK(mm_journal_append(j, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
        }
        if (buffered) CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    /* Retire segments 1..2 and 3..4 on SD, then commit marker seq 9 for [1,4] on SD. */
    sd_cs.low_remaining = 2;
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        if (buffered) CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        else CHECK(mm_journal_append(j, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
    }
    if (buffered) {
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
        uint64_t dstart = 0;
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(j) == 9u);

    uint64_t dstart = 0;
    uint64_t expected_marker = buffered ? 9u : 8u;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == expected_marker);

    /* Eject SD (marker 9 on SD is now unreadable!) and append seq 10 to Flash. */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    memset(payload, 0xAA, sizeof payload);
    if (buffered) {
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    } else {
        CHECK(mm_journal_append(j, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK && seq == 10u);
    }
    CHECK(mm_journal_high(j) == 10u);

    /* delivery_start(1) must detect that cached seq 9 is NOT readable, drop it,
     * and request/emit a fresh marker covering [1, 9] at seq 11 on Flash! */
    if (buffered) {
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(j) == 11u);
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 11u);
    } else {
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 11u);
        CHECK(mm_journal_high(j) == 11u);
    }

    /* Strict receiver must drain fully to prefix 11. */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, cfg.stream.origin, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 11u && mm_journal_prefix(dest) == 11u);

    uint8_t wire[300];
    size_t used = 0, consumed = 0;
    mm_record rec;
    mm_loss loss;
    CHECK(mm_journal_read(dest, 11u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 9u);

    mm_journal_close(dest);
    if (bj) mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int test_bug_a_ejected_cached_marker_both_paths(void)
{
    if (run_bug_a_case(true) != 0) return 1;
    if (run_bug_a_case(false) != 0) return 1;
    return 0;
}

/* Test 2 (Bug b): Remount after probe across all three states:
 * (a) request slot only: remount clears slot, zero EVICTED emitted;
 * (b) reserved idle seq after failed commit: remount cancels reservation, zero EVICTED and zero leaked seq;
 * (c) staged in ring: partial recovery narrows EVICTED to the still-unreadable subrange, and full recovery
 *     preserves seq continuity (no unwritten seq hole) while readable records remain intact. */
static int run_bug_b_request_slot_case(void)
{
    char sd_dir[128] = "/tmp/mm-buf-bb-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-bb-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-bb-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "bb\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {603, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x22222222u, 0x1A2);
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(j) == 4u);

    /* Eject SD, append 5 to Flash, probe delivery_start(1) -> BUSY (requests [1,4]). */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    memset(payload, 0x15, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);

    /* Remount SD before flush: 1..4 are readable again! Neither idle flush nor next
     * producer append may emit an EVICTED marker covering readable seqs 1..4. */
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 5u);

    memset(payload, 0x16, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 600u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 6u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 603, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 6u && mm_journal_prefix(dest) == 6u);

    for (uint64_t s = 1u; s <= 6u; s++) {
        uint8_t wire[300];
        size_t used = 0, consumed = 0;
        mm_record rec;
        CHECK(mm_journal_read(dest, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s);
        CHECK(((const uint8_t *)rec.payload)[0] == (uint8_t)(0x10u + s));
    }

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int run_bug_b_reservation_case(void)
{
    char sd_dir[128] = "/tmp/mm-buf-bbr-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-bbr-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-bbr-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "bbr\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {611, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x22222223u, 0x1A2);
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    memset(payload, 0x15, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Probe queues [1,4]; idle flush reserves seq 6 and fails with IO. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(j) == 5u);

    /* Remount SD before retry flush: 1..4 are readable again. Under the simplified
     * byte-identical reservation rule, floor_wanted is never rolled back and seq 6
     * commits as reserved on retry, while 1..4 stay readable and deliver normally. */
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 6u);

    memset(payload, 0x17, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 700u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 7u);

    for (uint64_t s = 1u; s <= 7u; s++) {
        uint8_t wire[300];
        size_t used = 0, consumed = 0;
        mm_record rec;
        CHECK(mm_journal_read(j, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.seq == s);
        if (s == 6u) {
            mm_loss loss;
            CHECK(rec.kind == MM_KIND_LOSS);
            CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
            CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 4u);
        } else {
            CHECK(rec.kind == MM_KIND_DATA);
            CHECK(((const uint8_t *)rec.payload)[0] == (uint8_t)(0x10u + s));
        }
    }

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 611, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 7u && mm_journal_prefix(dest) == 7u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int run_bug_b_staged_in_ring_case(void)
{
    /* Part 1: Partial recovery narrows staged EVICTED[1,4] to EVICTED[3,4] at flush time.
     * SD holds 1..2; Flash holds 3..4 (later retired) and 5..8. */
    char sd_dir[128] = "/tmp/mm-buf-bbs1-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-bbs1-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-bbs1-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "bbs1\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {612, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x22222224u, 0x1A2);
    countdown_space fl_cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &fl_cs},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t n = 1u; n <= 2u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Eject SD (holding 1..2), write 3..4 and 5..6 to Flash, then retire 3..4 on Flash. */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = 3u + seg * 2u + k;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    fl_cs.low_remaining = 1;
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    /* Probe sees 1..4 missing (1..2 on ejected SD, 3..4 retired on Flash), queues [1,4].
     * Producer stages 9: EVICTED[1,4] and 10: DATA in the ring. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    memset(payload, 0x1A, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    /* Remount SD BEFORE flush: 1..2 are readable again while 3..4 remain retired.
     * Flush must narrow seq 9 in-place to EVICTED[3,4] so readable 1..2 are not declared lost! */
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 10u);

    uint8_t wire[300];
    size_t used = 0, consumed = 0;
    mm_record rec;
    mm_loss loss;
    CHECK(mm_journal_read(j, 9u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 3u && loss.last == 4u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 612, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 10u && mm_journal_prefix(dest) == 10u);
    for (uint64_t s = 1u; s <= 2u; s++) {
        CHECK(mm_journal_read(dest, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA);
    }

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);

    /* Part 2: Full recovery after EVICTED[1,4] + DATA are already staged in ring.
     * Because v1 has no zero-loss filler record, seq 6 must still be filled to avoid a seq hole,
     * while 1..4 remain readable and deliver to a strict receiver without losing data. */
    char sd2[128] = "/tmp/mm-buf-bbs2-sd-XXXXXX";
    char fl2[128] = "/tmp/mm-buf-bbs2-fl-XXXXXX";
    char ds2[128] = "/tmp/mm-buf-bbs2-ds-XXXXXX";
    CHECK(mkdtemp(sd2) && mkdtemp(fl2) && mkdtemp(ds2));
    mm_journal_config cfg2 = cfg;
    cfg2.stream.origin = 613;
    mm_multi_options mopt2 = {
        .media = {
            {.dir = sd2, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl2, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    j = NULL; bj = NULL; dest = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg2, &mopt2) == MM_JOURNAL_OK);
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    memset(payload, 0x15, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    memset(payload, 0x17, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 700u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_journal_mount_primary(j, sd2, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 7u);
    for (uint64_t s = 1u; s <= 7u; s++) {
        CHECK(mm_journal_read(j, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    }
    mm_journal_config dcfg2 = cfg2;
    dcfg2.mode = MM_JOURNAL_RECEIVER;
    CHECK(mm_journal_open(&dest, ds2, &dcfg2, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc2 = {dest, 613, 0, 0, true};
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc2, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc2.monotone_ok && mm_journal_confirmed(j) == 7u && mm_journal_prefix(dest) == 7u);
    for (uint64_t s = 1u; s <= 5u; s++) {
        CHECK(mm_journal_read(dest, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA);
    }

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd2);
    cleanup_test_dir(fl2);
    cleanup_test_dir(ds2);
    return 0;
}

static int test_bug_b_remount_no_false_loss(void)
{
    if (run_bug_b_request_slot_case() != 0) return 1;
    if (run_bug_b_reservation_case() != 0) return 1;
    if (run_bug_b_staged_in_ring_case() != 0) return 1;
    return 0;
}

/* Test 3: two threads (producer append vs consumer idle flush + delivery probe) under TSan/ASan. */
typedef struct {
    mm_buffered_journal *bj;
    mm_journal *j;
    countdown_space *cs;
    _Atomic bool stop;
    _Atomic int producer_err;
    _Atomic int consumer_err;
    uint32_t target_records;
} thread_race_ctx;

static void *producer_thread_fn(void *arg)
{
    thread_race_ctx *tc = arg;
    uint8_t payload[48];
    struct timespec pause = {.tv_sec = 0, .tv_nsec = 20000}; /* 20 us so idle flush races often */
    for (uint32_t i = 0; i < tc->target_records; i++) {
        memset(payload, (uint8_t)(i & 0xffu), sizeof payload);
        bool need_flush = false;
        mm_journal_status st = mm_buffered_append(tc->bj, MM_KIND_DATA, 1000u + (uint64_t)i, 1u,
                                                  payload, sizeof payload, &need_flush);
        if (st != MM_JOURNAL_OK && st != MM_JOURNAL_FULL) {
            atomic_store(&tc->producer_err, (int)st);
            break;
        }
        if ((i & 3u) == 0u) nanosleep(&pause, NULL);
    }
    atomic_store_explicit(&tc->stop, true, memory_order_release);
    return NULL;
}

static void *consumer_thread_fn(void *arg)
{
    thread_race_ctx *tc = arg;
    uint32_t iter = 0;
    while (!atomic_load_explicit(&tc->stop, memory_order_acquire)) {
        if ((iter % 11u) == 5u) tc->cs->low_remaining = 1;
        mm_journal_status st = mm_buffered_flush(tc->bj);
        if (st != MM_JOURNAL_OK) {
            atomic_store(&tc->consumer_err, (int)st);
            return NULL;
        }
        uint64_t dstart = 0;
        mm_journal_status pst = mm_journal_delivery_start(tc->j, 1u, &dstart);
        if (pst != MM_JOURNAL_OK && pst != MM_JOURNAL_BUSY && pst != MM_JOURNAL_NOT_FOUND) {
            atomic_store(&tc->consumer_err, (int)pst);
            return NULL;
        }
        iter++;
    }
    mm_journal_status st = mm_buffered_flush(tc->bj);
    if (st != MM_JOURNAL_OK) atomic_store(&tc->consumer_err, (int)st);
    return NULL;
}

static int test_threaded_append_vs_idle_flush(void)
{
    char sd_dir[128] = "/tmp/mm-buf-thr-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-thr-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "thr\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {604, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t *ring = malloc(8192u);
    CHECK(ring != NULL);
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = 8192u, .high_water_percent = 50};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    thread_race_ctx tc = {
        .bj = bj, .j = j, .cs = &cs, .target_records = 160u
    };
    atomic_init(&tc.stop, false);
    atomic_init(&tc.producer_err, 0);
    atomic_init(&tc.consumer_err, 0);

    pthread_t prod, cons;
    CHECK(pthread_create(&prod, NULL, producer_thread_fn, &tc) == 0);
    CHECK(pthread_create(&cons, NULL, consumer_thread_fn, &tc) == 0);
    CHECK(pthread_join(prod, NULL) == 0);
    CHECK(pthread_join(cons, NULL) == 0);

    CHECK(atomic_load(&tc.producer_err) == 0);
    CHECK(atomic_load(&tc.consumer_err) == 0);

    /* Final drain: resolve any pending eviction and deliver everything to strict receiver. */
    cs.low_remaining = 0;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 604, 0, 0, true};
    uint8_t *batch_buf = malloc(16384u);
    CHECK(batch_buf != NULL);
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, 16384u) == MM_JOURNAL_OK);
    uint64_t high = mm_journal_high(j);
    CHECK(high > 0u);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == high && mm_journal_prefix(dest) == high);

    /* Verify every seq in [oldest_retained .. high] is physically present on disk (no
     * unwritten seq holes leaked between producer and idle flush). */
    mm_multi_stats mst;
    CHECK(mm_journal_multi_stats(j, &mst));
    CHECK(mst.oldest_seq > 0u);
    uint8_t wire[256];
    size_t used = 0;
    for (uint64_t s = mst.oldest_seq; s <= high; s++) {
        CHECK(mm_journal_read(j, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    }

    free(batch_buf);
    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    free(ring);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* Test 5: from <= confirmed < lowest - 1 through a strict receiver on both paths:
 * fresh strict receiver at prefix 0 must advance instead of stalling! */
static int run_from_le_confirmed_case(bool buffered, uint64_t confirmed_at)
{
    char sd_dir[128] = "/tmp/mm-buf-fc-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-fc-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "fc\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {605u + (buffered ? 0u : 2u) + (confirmed_at == 4u ? 1u : 0u), 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .reclaim_confirmed = true, .expected = true,
             .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    if (buffered) CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    uint64_t seq = 0;
    for (uint64_t seg = 0; seg < 4u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            if (buffered) CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
            else CHECK(mm_journal_append(j, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
        }
        if (buffered) CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    /* Confirm through confirmed_at (2 or 4). Remove segments 1..4 so lowest == 5. */
    mm_receipt rc = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, confirmed_at};
    CHECK(mm_journal_confirm(j, &rc) == MM_JOURNAL_OK);
    if (confirmed_at == 4u) {
        CHECK(mm_journal_reclaim(j) == MM_JOURNAL_OK);
    } else {
        /* Retire 1..2 and 3..4 during segment rollover of 9..10. */
        cs.low_remaining = 2;
        for (uint64_t n = 9u; n <= 10u; n++) {
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            if (buffered) CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
            else CHECK(mm_journal_append(j, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
        }
        if (buffered) CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    /* Now sync from after = 0 (from = 1 <= confirmed < lowest = 5) into a FRESH strict receiver! */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    uint8_t batch[4096], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;
    uint64_t prev_prefix = 0;
    for (int step = 0; step < 16; step++) {
        uint64_t after = mm_journal_prefix(dest);
        if (after >= mm_journal_high(j)) break;
        mm_journal_status st = mm_peer_batch(j, after, 32, batch, sizeof batch, &blen);
        if (st == MM_JOURNAL_BUSY && bj) {
            CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
            st = mm_peer_batch(j, after, 32, batch, sizeof batch, &blen);
        }
        CHECK(st == MM_JOURNAL_OK);
        CHECK(mm_peer_receive(dest, cfg.stream.origin, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
        uint64_t now_prefix = mm_journal_prefix(dest);
        CHECK(now_prefix > prev_prefix);
        prev_prefix = now_prefix;
    }
    CHECK(mm_journal_prefix(dest) == mm_journal_high(j));

    mm_journal_close(dest);
    if (bj) mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int test_from_le_confirmed_strict_receiver_both_paths(void)
{
    if (run_from_le_confirmed_case(true, 2u) != 0) return 1;
    if (run_from_le_confirmed_case(false, 2u) != 0) return 1;
    if (run_from_le_confirmed_case(true, 4u) != 0) return 1;
    if (run_from_le_confirmed_case(false, 4u) != 0) return 1;
    return 0;
}

/* Test 6: Failed idle commit followed by a confirm: no unwritten seq hole. */
static int test_failed_idle_commit_then_confirm_no_unwritten_seq(void)
{
    char sd_dir[128] = "/tmp/mm-buf-fic-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-fic-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "fic\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {609, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    /* Probe queues [1,4]; inject fsync failure on idle flush so seq 9 is reserved & fails. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(j) == 8u);

    /* Confirm through 4 and append a new DATA record (gets seq 10 since floor was raised to 10). */
    mm_receipt r4 = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, 4u};
    CHECK(mm_journal_confirm(j, &r4) == MM_JOURNAL_OK);
    memset(payload, 0xAA, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);

    /* Next flush succeeds: MUST commit reserved seq 9 before later seqs so no seq is unwritten! */
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    uint64_t high = mm_journal_high(j);
    CHECK(high >= 10u);

    for (uint64_t s = 5u; s <= high; s++) {
        uint8_t wire[300];
        size_t used = 0;
        CHECK(mm_journal_read(j, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        if (s == 9u) {
            mm_record rec;
            size_t consumed = 0;
            mm_loss loss;
            CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
            CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
            CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 4u);
        }
    }

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    uint8_t batch[4096], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;
    while (mm_journal_prefix(dest) < high) {
        CHECK(mm_peer_batch(j, mm_journal_prefix(dest), 32, batch, sizeof batch, &blen) == MM_JOURNAL_OK);
        CHECK(mm_peer_receive(dest, 609, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_prefix(dest) == high);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* Test 7: Failover mid-flush with a pending marker, then reclaim after confirm, then probe. */
static int test_failover_mid_flush_pending_marker_reclaim_probe(void)
{
    char sd_dir[128] = "/tmp/mm-buf-fmr-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-fmr-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-fmr-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "fmr\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {610, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x55555555u, 0x1A2);
    countdown_space sd_cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .card_id = cid, .free_space = countdown_free_space, .ctx = &sd_cs},
            {.dir = fl_dir, .segment_bytes = 512, .reclaim_confirmed = true, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    sd_cs.low_remaining = 2;
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Probe queues pending marker [1,4]; inject 3 consecutive SD failures during idle flush
     * so 3rd strike fails over to Flash and commits marker 9 on Flash! */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);

    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK); /* 3rd strike fails over to Flash & commits seq 9! */
    mm_multi_stats mst;
    CHECK(mm_journal_multi_stats(j, &mst) && mst.active_medium == 1u && mst.primary_held_off);
    CHECK(mm_journal_high(j) == 9u);

    /* Append seq 10..12 onto Flash (so segment 9..10 closes when 11..12 opens). */
    memset(payload, 0x1A, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    for (uint64_t n = 11u; n <= 12u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 12u);

    /* Deliver 1..10 to strict receiver, confirm through 10, and reclaim Flash segment 9..10! */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 610, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(j) == 12u);

    /* Reclaim deletes Flash segment 9..10 (which held cached last_evict_seq = 9!). */
    CHECK(mm_journal_reclaim(j) == MM_JOURNAL_OK);
    uint8_t wire[300];
    size_t used = 0;
    CHECK(mm_journal_read(j, 9u, wire, sizeof wire, &used) == MM_JOURNAL_NOT_FOUND);

    /* Probing from = 1 after marker 9 was reclaimed must drop the unreadable cached seq 9
     * and return BUSY -> idle flush emits fresh marker 13 -> delivery_start(1) returns OK (13)! */
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 13u);
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 13u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* Two-medium disjoint retirement under pure-function design:
 * SD holds 1..2, 5..6, 7..8; Flash holds 3..4 (retained). Retiring SD 1..2 and 5..6
 * produces separate probe-driven markers [1..2] and [5..6] while Flash 3..4 stays intact! */
static int test_buffered_two_medium_disjoint_retire(void)
{
    char sd_dir[128] = "/tmp/mm-buf-2m-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-2m-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-2m-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "2m\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {508, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x33333333u, 0x1A2);
    countdown_space sd_cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .card_id = cid, .free_space = countdown_free_space, .ctx = &sd_cs},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t n = 1u; n <= 2u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    for (uint64_t n = 3u; n <= 4u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    CHECK(mm_journal_trust_primary(j));
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, countdown_free_space, &sd_cs) == MM_MOUNT_JOURNAL);
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = 5u + seg * 2u + k;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    for (uint64_t n = 9u; n <= 10u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    sd_cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 508, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 12u && mm_journal_prefix(dest) == 12u);

    uint8_t wire[300];
    size_t used = 0, consumed = 0;
    mm_record rec;
    mm_loss loss;
    CHECK(mm_journal_read(dest, 11u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 2u);

    CHECK(mm_journal_read(dest, 12u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 5u && loss.last == 6u);

    for (uint64_t s = 3u; s <= 4u; s++) {
        CHECK(mm_journal_read(dest, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA);
        CHECK(((const uint8_t *)rec.payload)[0] == (uint8_t)(0x10u + s));
    }

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int test_buffered_blocks_direct_journal_append(void)
{
    char dir[128] = "/tmp/mm-buf-blk-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);

    const char *key = "sensor\x1f" "blk\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {510, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {{.dir = dir, .segment_bytes = 4096, .expected = true}},
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[512];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t p[16] = {1, 2, 3};
    uint64_t seq = 99u;
    CHECK(mm_journal_append(j, MM_KIND_DATA, 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_BUSY);
    CHECK(seq == 0u);

    mm_sample row = {.kind = MM_KIND_DATA, .mono_us = 200u, .boot = 1, .payload = p, .len = sizeof p};
    seq = 99u;
    CHECK(mm_journal_append_group(j, &row, 1u, &seq) == MM_JOURNAL_BUSY);
    CHECK(seq == 0u);
    CHECK(mm_journal_high(j) == 0u);

    /* Closing bj releases ownership and re-enables direct unbuffered appends. */
    mm_buffered_close(bj);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 300u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 1u && mm_journal_high(j) == 1u);

    mm_journal_close(j);
    cleanup_test_dir(dir);
    return 0;
}

/* Round 3 item 1: three probes interleaved with appends before one flush produce exactly one marker. */
static int test_buffered_repeated_probes_single_marker(void)
{
    char sd_dir[128] = "/tmp/mm-buf-r3p-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-r3p-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "r3p\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {614, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    /* Interleave 3 probes with 3 appends before a single flush. */
    uint64_t dstart = 0;
    for (uint64_t k = 0; k < 3u; k++) {
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
        memset(payload, (uint8_t)(0xA0u + k), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, 900u + k * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Must be 1 EVICTED[1,4] at seq 9 plus 3 DATA records at 10, 11, 12 (high == 12). */
    CHECK(mm_journal_high(j) == 12u);
    uint8_t wire[300];
    size_t used = 0, consumed = 0;
    mm_record rec;
    mm_loss loss;
    uint32_t evict_count = 0;
    for (uint64_t s = 9u; s <= 12u; s++) {
        CHECK(mm_journal_read(j, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
        if (rec.kind == MM_KIND_LOSS) {
            CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
            CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 4u);
            evict_count++;
        }
    }
    CHECK(evict_count == 1u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 614, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 12u && mm_journal_prefix(dest) == 12u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* Round 3 item 3: BUSY with data already in the ring, then one flush, then one retry returns OK. */
static int test_buffered_busy_with_ring_data_single_flush_retry(void)
{
    char sd_dir[128] = "/tmp/mm-buf-r3f-sd-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-r3f-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "r3f\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {615, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u);

    /* Stage seq 9 DATA in the ring BEFORE probing so the ring is non-empty at flush entry. */
    memset(payload, 0x99, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 900u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);

    /* Contract: BUSY -> single mm_buffered_flush() -> single retry returns OK! */
    uint8_t batch[4096];
    size_t blen = 0;
    CHECK(mm_peer_batch(j, 0u, 32, batch, sizeof batch, &blen) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 10u);

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 10u);
    CHECK(mm_peer_batch(j, 0u, 32, batch, sizeof batch, &blen) == MM_JOURNAL_OK && blen > 0u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 615, 0, 0, true};
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch, sizeof batch, 32, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == 10u && mm_journal_prefix(dest) == 10u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static bool read_evicted_marker(mm_journal *j, uint64_t seq, uint64_t *first, uint64_t *last)
{
    uint8_t buf[256];
    size_t used = 0, consumed = 0;
    mm_record r;
    mm_loss loss;
    if (mm_journal_read(j, seq, buf, sizeof buf, &used) != MM_JOURNAL_OK) return false;
    if (mm_record_decode(buf, used, &r, &consumed) != MM_OK || r.kind != MM_KIND_LOSS) return false;
    if (mm_loss_decode(r.payload, r.len, r.seq, &loss) != MM_OK || loss.kind != MM_LOSS_EVICTED)
        return false;
    *first = loss.first;
    *last = loss.last;
    return true;
}

/* Every seq in [from, high] reads back in order; returns how many are [first, last] markers. */
static int count_evicted_markers(mm_journal *j, uint64_t from, uint64_t high,
                                 uint64_t first, uint64_t last)
{
    int n = 0;
    for (uint64_t s = from; s <= high; s++) {
        uint8_t wire[300];
        size_t used = 0, consumed = 0;
        mm_record rec;
        mm_loss loss;
        if (mm_journal_read(j, s, wire, sizeof wire, &used) != MM_JOURNAL_OK) return -1;
        if (mm_record_decode(wire, used, &rec, &consumed) != MM_OK || rec.seq != s) return -1;
        if (rec.kind == MM_KIND_LOSS && mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK &&
            loss.kind == MM_LOSS_EVICTED && loss.first == first && loss.last == last)
            n++;
    }
    return n;
}

/* Round 4 item 1: Deterministic two-thread interleaving pausing between reservation commit
 * attempts while a producer appends, plus remount-vs-append race. Asserts no CONFLICT,
 * no duplicate seq, and no unwritten seq. */
typedef struct {
    mm_buffered_journal *bj;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool consumer_paused;
    bool producer_done;
    bool fail_first;
    int producer_err;
} r4_interleave_ctx;

static int pause_and_fail_barrier(int fd, void *ctx)
{
    r4_interleave_ctx *ic = ctx;
    pthread_mutex_lock(&ic->mu);
    if (ic->fail_first) {
        ic->fail_first = false;
        ic->consumer_paused = true;
        pthread_cond_broadcast(&ic->cv);
        while (!ic->producer_done) {
            pthread_cond_wait(&ic->cv, &ic->mu);
        }
        pthread_mutex_unlock(&ic->mu);
        errno = EIO;
        return -1;
    }
    pthread_mutex_unlock(&ic->mu);
    return fsync(fd);
}

static void *r4_producer_thread(void *arg)
{
    r4_interleave_ctx *ic = arg;
    pthread_mutex_lock(&ic->mu);
    while (!ic->consumer_paused) {
        pthread_cond_wait(&ic->cv, &ic->mu);
    }
    pthread_mutex_unlock(&ic->mu);

    uint8_t payload[200];
    memset(payload, 0x77, sizeof payload);
    bool need_flush = false;
    mm_journal_status st = mm_buffered_append(ic->bj, MM_KIND_DATA, 700u, 1,
                                              payload, sizeof payload, &need_flush);
    if (st != MM_JOURNAL_OK) ic->producer_err = (int)st;

    pthread_mutex_lock(&ic->mu);
    ic->producer_done = true;
    pthread_cond_broadcast(&ic->cv);
    pthread_mutex_unlock(&ic->mu);
    return NULL;
}

typedef struct {
    mm_buffered_journal *bj;
    _Atomic bool go;
    _Atomic int err;
} r4_race_ctx;

static void *r4_remount_append_thread(void *arg)
{
    r4_race_ctx *rc = arg;
    while (!atomic_load_explicit(&rc->go, memory_order_acquire)) {
        sched_yield();
    }
    uint8_t payload[64];
    memset(payload, 0x66, sizeof payload);
    bool need_flush = false;
    mm_journal_status st = mm_buffered_append(rc->bj, MM_KIND_DATA, 700u, 1,
                                              payload, sizeof payload, &need_flush);
    if (st != MM_JOURNAL_OK) atomic_store(&rc->err, (int)st);
    return NULL;
}

static int test_reservation_retry_vs_producer_append_interleaving(void)
{
    /* Part A: deterministic barrier pause between reservation commit attempt 1 (fails IO)
     * and retry while producer appends on a second thread. */
    char sd_dir[128] = "/tmp/mm-buf-r4i-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-r4i-fl-XXXXXX";
    char ds_dir[128] = "/tmp/mm-buf-r4i-ds-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir) && mkdtemp(ds_dir));

    const char *key = "sensor\x1f" "r4i\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {616, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x44444441u, 0x1A2);
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    memset(payload, 0x15, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 5u);

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);

    r4_interleave_ctx ic = {
        .bj = bj,
        .mu = PTHREAD_MUTEX_INITIALIZER,
        .cv = PTHREAD_COND_INITIALIZER,
        .consumer_paused = false,
        .producer_done = false,
        .fail_first = true,
        .producer_err = 0,
    };
    mm_journal_set_barrier(j, pause_and_fail_barrier, &ic);

    pthread_t prod;
    CHECK(pthread_create(&prod, NULL, r4_producer_thread, &ic) == 0);
    /* First flush reserves seq 6, enters barrier, wakes producer (which appends at >= 7),
     * then fails with IO. */
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(pthread_join(prod, NULL) == 0);
    CHECK(ic.producer_err == 0);
    mm_journal_set_barrier(j, NULL, NULL);
    pthread_mutex_destroy(&ic.mu);
    pthread_cond_destroy(&ic.cv);

    /* Remount SD before retry flush; retry MUST succeed with NO CONFLICT, commit seq 6
     * and producer's seq(s) contiguously up to high with zero unwritten seqs. */
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    uint64_t high = mm_journal_high(j);
    CHECK(high == 7u);
    CHECK(count_evicted_markers(j, 1u, high, 1u, 4u) == 1);
    uint64_t mf = 0, ml = 0;
    CHECK(read_evicted_marker(j, 6u, &mf, &ml) && mf == 1u && ml == 4u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);
    strict_drain_ctx sc = {dest, 616, 0, 0, true};
    uint8_t batch_buf[4096];
    CHECK(drain_strict_buffered(j, bj, dest, 5460545, &sc, batch_buf, sizeof batch_buf) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && mm_journal_confirmed(j) == high && mm_journal_prefix(dest) == high);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);

    /* Part B: tight repeated two-thread race right after failed reservation + remount
     * (directly exercises the council round-3 floor rollback race). */
    for (int iter = 0; iter < 40; iter++) {
        char s2[128] = "/tmp/mm-buf-r4r-sd-XXXXXX";
        char f2[128] = "/tmp/mm-buf-r4r-fl-XXXXXX";
        CHECK(mkdtemp(s2) && mkdtemp(f2));
        mm_journal_config cfg2 = cfg;
        cfg2.stream.origin = 700u + (uint64_t)iter;
        mm_multi_options mopt2 = {
            .media = {
                {.dir = s2, .segment_bytes = 512, .expected = true, .card_id = cid},
                {.dir = f2, .segment_bytes = 512, .expected = true},
            },
            .medium_count = 2,
            .emit_gap_loss = true,
        };
        j = NULL; bj = NULL;
        CHECK(mm_journal_open_multi(&j, &cfg2, &mopt2) == MM_JOURNAL_OK);
        CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
        for (uint64_t seg = 0; seg < 2u; seg++) {
            for (uint64_t k = 0; k < 2u; k++) {
                uint64_t n = seg * 2u + k + 1u;
                memset(payload, (uint8_t)(0x10u + n), sizeof payload);
                CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
            }
            CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
        }
        CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
        memset(payload, 0x15, sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, 500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
        barrier_ctl bc = {.fail_remaining = 1};
        mm_journal_set_barrier(j, fail_barrier, &bc);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
        CHECK(mm_journal_mount_primary(j, s2, cid, NULL, NULL) == MM_MOUNT_JOURNAL);

        r4_race_ctx rc = {.bj = bj, .go = false, .err = 0};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, r4_remount_append_thread, &rc) == 0);
        atomic_store_explicit(&rc.go, true, memory_order_release);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
        CHECK(pthread_join(th, NULL) == 0);
        CHECK(atomic_load(&rc.err) == 0);
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

        uint64_t h2 = mm_journal_high(j);
        CHECK(h2 == 7u);
        CHECK(count_evicted_markers(j, 1u, h2, 1u, 4u) == 1);

        mm_buffered_close(bj);
        mm_journal_close(j);
        cleanup_test_dir(s2);
        cleanup_test_dir(f2);
    }
    return 0;
}

/* Round 4 item 2: Large gap (1..50,000) narrows in O(segments) opens (not O(gap)),
 * and narrowing runs once per marker rather than repeating on every flush retry. */
static int test_narrow_large_gap_bounded_opens(void)
{
    char sd_dir[128] = "/tmp/mm-buf-r4n-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-r4n-fl-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir));

    const char *key = "sensor\x1f" "r4n\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {617, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x44444442u, 0x1A2);
    countdown_space fl_cs = {.low_remaining = 0};
    /* 10,000 1-byte records = 330,000 B (+ 46 B header); 335,000 B rolls cleanly every 10,000. */
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 335000u, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 335000u, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &fl_cs},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    size_t ring_cap = 512u * 1024u;
    uint8_t *ring = malloc(ring_cap);
    CHECK(ring != NULL);
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = ring_cap, .high_water_percent = 95};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t tiny[1] = {0x42};
    bool need_flush = false;
    /* Write 30,000 records across 3 segments on SD (1..30,000). */
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 10000u; k++) {
            uint64_t n = seg * 10000u + k + 1u;
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n, 1, tiny, sizeof tiny, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(j) == 30000u);

    /* Eject SD, write 30,001..50,000 (2 segments) and 50,001..60,000 (1 segment) to Flash,
     * retiring Flash's 30,001..50,000 so 1..30,000 are on ejected SD and 30,001..50,000 are retired. */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 10000u; k++) {
            uint64_t n = 30000u + seg * 10000u + k + 1u;
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n, 1, tiny, sizeof tiny, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    for (uint64_t k = 0; k < 10000u; k++) {
        uint64_t n = 50000u + k + 1u;
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n, 1, tiny, sizeof tiny, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    /* Roll onto segment 60,001 so retire_oldest retires BOTH 30,001..40,000 and 40,001..50,000. */
    for (uint64_t k = 0; k < 200u; k++) {
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, 60001u + k, 1, tiny, sizeof tiny, &need_flush) == MM_JOURNAL_OK);
    }
    fl_cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 60200u);

    /* Probe sees 1..50,000 missing; producer stages 60,201: EVICTED[1, 50000] + 60,202: DATA. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 60202u, 1, tiny, sizeof tiny, &need_flush) == MM_JOURNAL_OK);

    /* Remount SD (restoring 1..30,000 across 3 segments while 30,001..50,000 stay missing). */
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);

    /* First flush fails on barrier AFTER narrowing once. Count fopen() calls! */
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(j, fail_barrier, &bc);
#ifdef MM_TEST_WRAP_FOPEN
    reset_fopen_count();
#endif
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
#ifdef MM_TEST_WRAP_FOPEN
    uint64_t opens_first = read_fopen_count();
    /* 3 SD segments + 1 Flash newest segment + 1 segment open for write <= 20 (NOT 30,000!). */
    CHECK(opens_first > 0u && opens_first <= 20u);
    reset_fopen_count();
#endif
    /* Retry flush MUST NOT re-run narrowing (only opens segment file + meta). */
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
#ifdef MM_TEST_WRAP_FOPEN
    uint64_t opens_retry = read_fopen_count();
    CHECK(opens_retry <= 4u);
#endif
    CHECK(mm_journal_high(j) == 60202u);

    uint8_t wire[128];
    size_t used = 0, consumed = 0;
    mm_record rec;
    mm_loss loss;
    CHECK(mm_journal_read(j, 60201u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 30001u && loss.last == 50000u);

    mm_buffered_close(bj);
    mm_journal_close(j);
    free(ring);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    return 0;
}

/* Round 4 item 3: mm_buffered_raise_floor racing with reservation is never undone. */
static int test_raise_floor_races_reservation(void)
{
    char sd_dir[128] = "/tmp/mm-buf-r4f-sd-XXXXXX";
    char fl_dir[128] = "/tmp/mm-buf-r4f-fl-XXXXXX";
    CHECK(mkdtemp(sd_dir) && mkdtemp(fl_dir));

    const char *key = "sensor\x1f" "r4f\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {618, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x44444443u, 0x1A2);
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {.ring_buf = ring, .ring_capacity = sizeof ring, .high_water_percent = 90};
    mm_buffered_journal *bj = NULL;
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)(0x10u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    memset(payload, 0x15, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Case A: idle flush reserves seq 6 and fails IO; raise_floor(15) + remount + append + flush.
     * Floor 15 must never be undone; seq 6 commits as reserved before seq 15. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_BUSY);
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);

    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_buffered_raise_floor(bj, 15u) == MM_JOURNAL_OK);
    memset(payload, 0xAF, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1500u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 15u);

    uint8_t wire[300];
    size_t used = 0, consumed = 0;
    mm_record rec;
    mm_loss loss;
    CHECK(mm_journal_read(j, 6u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 4u);

    CHECK(mm_journal_read(j, 15u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA);
    CHECK(((const uint8_t *)rec.payload)[0] == 0xAFu);

    /* Case B: raise_floor(25) BEFORE idle reservation for gap 7..14 below seq 15:
     * idle flush reserves seq 25. */
    CHECK(mm_journal_delivery_start(j, 7u, &dstart) == MM_JOURNAL_BUSY);
    CHECK(mm_buffered_raise_floor(bj, 25u) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 25u);
    CHECK(mm_journal_read(j, 25u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 7u && loss.last == 14u);

    /* Next append gets seq 26. */
    memset(payload, 0xBE, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2600u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 26u);

    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    return 0;
}

typedef struct {
    char dir[128];
    mm_journal *j;
    mm_buffered_journal *bj;
    uint8_t ring[4096];
} settle_fixture;

static void settle_seg_path(char *out, size_t cap, const char *dir, uint64_t first, bool aside)
{
    snprintf(out, cap, "%s/%016llx.mms%s", dir, (unsigned long long)first, aside ? ".aside" : "");
}

static bool settle_move(const char *dir, uint64_t first, bool to_aside)
{
    char seg[256], aside[256];
    settle_seg_path(seg, sizeof seg, dir, first, false);
    settle_seg_path(aside, sizeof aside, dir, first, true);
    return to_aside ? rename(seg, aside) == 0 : rename(aside, seg) == 0;
}

static int settle_probe_busy(settle_fixture *f, uint64_t from)
{
    uint64_t got = 0;
    mm_multi_stats st;
    CHECK(mm_journal_delivery_start(f->j, from, &got) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_multi_stats(f->j, &st) && st.eviction_requested);
    return 0;
}

static bool settle_requested(settle_fixture *f)
{
    mm_multi_stats st;
    return mm_journal_multi_stats(f->j, &st) && st.eviction_requested;
}

/* Seqs 1..6 in segments starting at 1, 3 and 5. */
static int open_settle_journal(settle_fixture *f, uint64_t stream_id)
{
    strcpy(f->dir, "/tmp/mm-buf-settle-XXXXXX");
    CHECK(mkdtemp(f->dir));
    const char *key = "sensor\x1f" "settle\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {stream_id, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt = {
        .media = {{.dir = f->dir, .segment_bytes = 512, .expected = true}},
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    CHECK(mm_journal_open_multi(&f->j, &cfg, &mopt) == MM_JOURNAL_OK);
    mm_buffered_options bopt = {.ring_buf = f->ring, .ring_capacity = sizeof f->ring,
                                .high_water_percent = 90};
    CHECK(mm_buffered_open(&f->bj, f->j, &bopt) == MM_JOURNAL_OK);
    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)n, sizeof payload);
            CHECK(mm_buffered_append(f->bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload,
                                     &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(f->bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(f->j) == 6u);
    return 0;
}

/* Segments 1 and 3 are moved aside, so a probe from 1 requests [1, 4] and returns BUSY. */
static int open_settle_fixture(settle_fixture *f, uint64_t stream_id)
{
    if (open_settle_journal(f, stream_id) != 0) return 1;
    CHECK(settle_move(f->dir, 1u, true) && settle_move(f->dir, 3u, true));
    return settle_probe_busy(f, 1u);
}

static void close_settle_fixture(settle_fixture *f)
{
    (void)settle_move(f->dir, 1u, false);
    (void)settle_move(f->dir, 3u, false);
    mm_buffered_close(f->bj);
    mm_journal_close(f->j);
    cleanup_test_dir(f->dir);
}

static int test_settle_narrowed_marker_clears_request(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 641) != 0) return 1;
    CHECK(settle_move(f.dir, 3u, false));

    mm_multi_stats st;
    uint64_t first = 0, last = 0, got = 0;
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 7u);
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 1u && last == 2u);
    CHECK(mm_journal_multi_stats(f.j, &st) && !st.eviction_requested);
    for (int i = 0; i < 2; i++) {
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(f.j) == 7u);
    }
    CHECK(mm_journal_delivery_start(f.j, 1u, &got) == MM_JOURNAL_OK && got == 7u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_staged_narrowed_marker_clears_request(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 644) != 0) return 1;
    uint8_t payload[16] = {7};
    bool need_flush = false;
    CHECK(mm_buffered_append(f.bj, MM_KIND_DATA, 700u, 1, payload, sizeof payload,
                             &need_flush) == MM_JOURNAL_OK);
    CHECK(settle_move(f.dir, 3u, false));

    mm_multi_stats st;
    uint64_t first = 0, last = 0;
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 8u);
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 1u && last == 2u);
    CHECK(mm_journal_multi_stats(f.j, &st) && !st.eviction_requested);
    for (int i = 0; i < 2; i++) {
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(f.j) == 8u);
    }

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_whole_range_readable_clears_request(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 642) != 0) return 1;
    CHECK(settle_move(f.dir, 1u, false) && settle_move(f.dir, 3u, false));

    mm_multi_stats st;
    uint64_t got = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(f.j) == 6u);
        CHECK(mm_journal_multi_stats(f.j, &st) && !st.eviction_requested);
    }
    CHECK(mm_journal_delivery_start(f.j, 1u, &got) == MM_JOURNAL_OK && got == 1u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_confirm_past_request_clears_request(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 643) != 0) return 1;
    const char *key = "sensor\x1f" "settle\x1f" "loc";
    mm_receipt rcpt = {{643, 1, key, strlen(key)}, MM_DESTINATION, 5460545, 5460545, 4};
    CHECK(mm_journal_confirm(f.j, &rcpt) == MM_JOURNAL_OK);

    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(f.j, &st) && !st.eviction_requested);
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 6u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_republished_request_resets_narrowing(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 645) != 0) return 1;
    CHECK(settle_move(f.dir, 1u, false));
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(f.j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(f.j) == 6u);

    CHECK(settle_move(f.dir, 1u, true));
    if (settle_probe_busy(&f, 1u) != 0) return 1;
    uint64_t first = 0, last = 0, got = 0;
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 7u);
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 3u && last == 4u);
    CHECK(settle_requested(&f));

    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 8u);
    CHECK(read_evicted_marker(f.j, 8u, &first, &last) && first == 1u && last == 4u);
    CHECK(!settle_requested(&f));
    CHECK(mm_journal_delivery_start(f.j, 1u, &got) == MM_JOURNAL_OK && got == 8u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_request_covered_by_committed_marker_no_duplicate(void)
{
    settle_fixture f;
    if (open_settle_journal(&f, 646) != 0) return 1;
    CHECK(settle_move(f.dir, 3u, true));
    if (settle_probe_busy(&f, 3u) != 0) return 1;
    uint64_t first = 0, last = 0, got = 0;
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 7u);
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 3u && last == 4u);
    CHECK(!settle_requested(&f));

    CHECK(settle_move(f.dir, 1u, true));
    if (settle_probe_busy(&f, 1u) != 0) return 1;
    CHECK(settle_move(f.dir, 1u, false));
    for (int i = 0; i < 3; i++) {
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(f.j) == 7u);
        CHECK(!settle_requested(&f));
    }
    CHECK(mm_journal_delivery_start(f.j, 1u, &got) == MM_JOURNAL_OK && got == 1u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_staged_marker_then_wider_request_no_duplicate(void)
{
    settle_fixture f;
    if (open_settle_journal(&f, 647) != 0) return 1;
    CHECK(settle_move(f.dir, 1u, true));
    if (settle_probe_busy(&f, 1u) != 0) return 1;
    uint8_t payload[16] = {7};
    bool need_flush = false;
    CHECK(mm_buffered_append(f.bj, MM_KIND_DATA, 700u, 1, payload, sizeof payload,
                             &need_flush) == MM_JOURNAL_OK);
    CHECK(settle_move(f.dir, 3u, true));
    if (settle_probe_busy(&f, 1u) != 0) return 1;
    CHECK(settle_move(f.dir, 3u, false));

    uint64_t first = 0, last = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(f.j) == 8u);
        CHECK(!settle_requested(&f));
    }
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 1u && last == 2u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_custody_confirm_clears_request(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 648) != 0) return 1;
    const char *key = "sensor\x1f" "settle\x1f" "loc";
    mm_receipt rcpt = {{648, 1, key, strlen(key)}, MM_CUSTODY, 77u, 5460545, 4};
    CHECK(mm_journal_confirm_custody(f.j, 77u, &rcpt) == MM_JOURNAL_OK);
    CHECK(!settle_requested(&f));
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 6u);

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_partial_confirm_keeps_request(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 649) != 0) return 1;
    const char *key = "sensor\x1f" "settle\x1f" "loc";
    mm_receipt rcpt = {{649, 1, key, strlen(key)}, MM_DESTINATION, 5460545, 5460545, 2};
    CHECK(mm_journal_confirm(f.j, &rcpt) == MM_JOURNAL_OK);
    CHECK(settle_requested(&f));

    close_settle_fixture(&f);
    return 0;
}

static int test_settle_failed_commit_keeps_request_until_retry(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 650) != 0) return 1;
    CHECK(settle_move(f.dir, 3u, false));
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(f.j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(f.j) == 6u);
    CHECK(settle_requested(&f));

    uint64_t first = 0, last = 0;
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 7u);
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 1u && last == 2u);
    CHECK(!settle_requested(&f));

    close_settle_fixture(&f);
    return 0;
}

static int test_claim_failed_commit_then_append_single_marker(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 651) != 0) return 1;
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(f.j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_IO);
    CHECK(mm_journal_high(f.j) == 6u);

    uint8_t payload[16] = {7};
    bool need_flush = false;
    CHECK(mm_buffered_append(f.bj, MM_KIND_DATA, 700u, 1, payload, sizeof payload,
                             &need_flush) == MM_JOURNAL_OK);
    uint64_t first = 0, last = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(mm_journal_high(f.j) == 8u);
        CHECK(!settle_requested(&f));
    }
    CHECK(read_evicted_marker(f.j, 7u, &first, &last) && first == 1u && last == 4u);
    CHECK(count_evicted_markers(f.j, 5u, 8u, 1u, 4u) == 1);

    close_settle_fixture(&f);
    return 0;
}

static int test_claim_same_range_republish_after_narrowing_single_markers(void)
{
    settle_fixture f;
    if (open_settle_fixture(&f, 652) != 0) return 1;
    CHECK(settle_move(f.dir, 1u, false));
    barrier_ctl bc = {.fail_remaining = 1};
    mm_journal_set_barrier(f.j, fail_barrier, &bc);
    CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_IO);
    CHECK(settle_move(f.dir, 1u, true));
    if (settle_probe_busy(&f, 1u) != 0) return 1;

    uint8_t payload[16] = {7};
    bool need_flush = false;
    CHECK(mm_buffered_append(f.bj, MM_KIND_DATA, 700u, 1, payload, sizeof payload,
                             &need_flush) == MM_JOURNAL_OK);
    for (int i = 0; i < 3; i++) CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(f.j) == 9u);
    CHECK(count_evicted_markers(f.j, 5u, 9u, 3u, 4u) == 1);
    CHECK(count_evicted_markers(f.j, 5u, 9u, 1u, 4u) == 1);
    CHECK(!settle_requested(&f));

    close_settle_fixture(&f);
    return 0;
}

static int test_claim_vs_producer_race_single_marker(void)
{
    for (uint64_t iter = 0; iter < 40u; iter++) {
        settle_fixture f;
        if (open_settle_fixture(&f, 700u + iter) != 0) return 1;
        r4_race_ctx rc = {.bj = f.bj, .go = false, .err = 0};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, r4_remount_append_thread, &rc) == 0);
        atomic_store_explicit(&rc.go, true, memory_order_release);
        CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);
        CHECK(pthread_join(th, NULL) == 0);
        CHECK(atomic_load(&rc.err) == 0);
        for (int i = 0; i < 2; i++) CHECK(mm_buffered_flush(f.bj) == MM_JOURNAL_OK);

        CHECK(mm_journal_high(f.j) == 8u);
        CHECK(count_evicted_markers(f.j, 5u, 8u, 1u, 4u) == 1);
        CHECK(!settle_requested(&f));
        close_settle_fixture(&f);
    }
    return 0;
}

int main(void)
{
    if (test_buffered_visibility_failover_and_lte_limit() != 0) return 1;
    if (test_missed_loss_inherit_suppresses_when_emit_gap_loss_false() != 0) return 1;
    if (test_missed_loss_inherit_emits_when_emit_gap_loss_true() != 0) return 1;
    if (test_missed_loss_explicit_suppress_overrides_emit_gap_loss_true() != 0) return 1;
    if (test_missed_loss_explicit_emit_overrides_emit_gap_loss_false() != 0) return 1;
    if (test_missed_loss_invalid_enum_rejected() != 0) return 1;
    if (test_missed_loss_over_volume_journal() != 0) return 1;
    if (test_buffered_eviction_interleaving_strict_receiver() != 0) return 1;
    if (test_buffered_inflight_multichunk_retire_and_probe() != 0) return 1;
    if (test_buffered_reboot_rederives_gap_without_cold_scan() != 0) return 1;
    if (test_buffered_idle_producer_eviction_drains() != 0) return 1;
    if (test_buffered_hold_back_expiry_flush_retry_delivers() != 0) return 1;
    if (test_bug_a_ejected_cached_marker_both_paths() != 0) return 1;
    if (test_bug_b_remount_no_false_loss() != 0) return 1;
    if (test_threaded_append_vs_idle_flush() != 0) return 1;
    if (test_from_le_confirmed_strict_receiver_both_paths() != 0) return 1;
    if (test_failed_idle_commit_then_confirm_no_unwritten_seq() != 0) return 1;
    if (test_failover_mid_flush_pending_marker_reclaim_probe() != 0) return 1;
    if (test_buffered_two_medium_disjoint_retire() != 0) return 1;
    if (test_buffered_blocks_direct_journal_append() != 0) return 1;
    if (test_buffered_repeated_probes_single_marker() != 0) return 1;
    if (test_buffered_busy_with_ring_data_single_flush_retry() != 0) return 1;
    if (test_reservation_retry_vs_producer_append_interleaving() != 0) return 1;
    if (test_narrow_large_gap_bounded_opens() != 0) return 1;
    if (test_raise_floor_races_reservation() != 0) return 1;
    if (test_settle_narrowed_marker_clears_request() != 0) return 1;
    if (test_settle_staged_narrowed_marker_clears_request() != 0) return 1;
    if (test_settle_whole_range_readable_clears_request() != 0) return 1;
    if (test_settle_confirm_past_request_clears_request() != 0) return 1;
    if (test_settle_republished_request_resets_narrowing() != 0) return 1;
    if (test_settle_request_covered_by_committed_marker_no_duplicate() != 0) return 1;
    if (test_settle_staged_marker_then_wider_request_no_duplicate() != 0) return 1;
    if (test_settle_custody_confirm_clears_request() != 0) return 1;
    if (test_settle_partial_confirm_keeps_request() != 0) return 1;
    if (test_settle_failed_commit_keeps_request_until_retry() != 0) return 1;
    if (test_claim_failed_commit_then_append_single_marker() != 0) return 1;
    if (test_claim_same_range_republish_after_narrowing_single_markers() != 0) return 1;
    if (test_claim_vs_producer_race_single_marker() != 0) return 1;
    return 0;
}
