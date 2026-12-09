// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/buffered.h"
#include "micromeerschaum/journal.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/sender.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static int test_buffered_inflight_multichunk_retire_and_coalesce(void)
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

    /* Stage one more append: materializes MM_LOSS_EVICTED(1..40) at seq 341 and DATA at 342.
     * Simultaneously trigger retirement of segment 41..60 during THIS flush so the
     * pending eviction expands to (1..60) and is NOT prematurely cleared by (1..40). */
    memset(payload, 0xE1, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 3410u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    cs.low_remaining = 1;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 342u);

    /* Next append emits the expanded MM_LOSS_EVICTED(1..60) at seq 343 and DATA at 344. */
    memset(payload, 0xE2, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 3430u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 344u);

    /* Deliver everything through strict receiver; prefix must advance monotonically to 344. */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 504, 0, 0, true};
    uint8_t *batch_buf = malloc(16384u);
    CHECK(batch_buf != NULL);
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, 16384u, 32, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok);
    CHECK(sr.through == 344u && mm_journal_confirmed(j) == 344u && mm_journal_prefix(dest) == 344u);

    uint8_t wire[128];
    size_t used = 0;
    mm_record rec;
    size_t consumed = 0;
    mm_loss loss;
    CHECK(mm_journal_read(dest, 343u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 60u);

    free(batch_buf);
    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    free(ring);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

/* 4-key-only metadata store (matches legacy callers that only persist floor/boot/sd_bad/acked). */
typedef struct {
    uint64_t floor, boot, sd_bad, acked;
    bool has_floor, has_boot, has_sd_bad, has_acked;
    bool saw_unknown_key;
} kv4_meta_state;

static bool kv4_meta_get(void *ctx, const char *key, uint64_t *out)
{
    kv4_meta_state *m = ctx;
    if (!strcmp(key, "floor") && m->has_floor) { *out = m->floor; return true; }
    if (!strcmp(key, "boot") && m->has_boot) { *out = m->boot; return true; }
    if (!strcmp(key, "sd_bad") && m->has_sd_bad) { *out = m->sd_bad; return true; }
    if (!strcmp(key, "acked") && m->has_acked) { *out = m->acked; return true; }
    if (strcmp(key, "floor") && strcmp(key, "boot") && strcmp(key, "sd_bad") && strcmp(key, "acked"))
        m->saw_unknown_key = true;
    return false;
}

static bool kv4_meta_set(void *ctx, const char *key, uint64_t value)
{
    kv4_meta_state *m = ctx;
    if (!strcmp(key, "floor")) { m->floor = value; m->has_floor = true; return true; }
    if (!strcmp(key, "boot")) { m->boot = value; m->has_boot = true; return true; }
    if (!strcmp(key, "sd_bad")) { m->sd_bad = value; m->has_sd_bad = true; return true; }
    if (!strcmp(key, "acked")) { m->acked = value; m->has_acked = true; return true; }
    m->saw_unknown_key = true;
    return false;
}

static bool kv4_meta_erase(void *ctx, const char *key)
{
    kv4_meta_state *m = ctx;
    bool had = false;
    if (!strcmp(key, "floor")) { had = m->has_floor; m->has_floor = false; m->floor = 0; }
    else if (!strcmp(key, "boot")) { had = m->has_boot; m->has_boot = false; m->boot = 0; }
    else if (!strcmp(key, "sd_bad")) { had = m->has_sd_bad; m->has_sd_bad = false; m->sd_bad = 0; }
    else if (!strcmp(key, "acked")) { had = m->has_acked; m->has_acked = false; m->acked = 0; }
    else m->saw_unknown_key = true;
    return had;
}

static int run_pending_eviction_reboot_case(bool use_custom_meta)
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
    kv4_meta_state kvs = {0};
    mm_meta_store meta = {kv4_meta_get, kv4_meta_set, kv4_meta_erase, &kvs};
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .meta = use_custom_meta ? &meta : NULL,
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
            memset(payload, (uint8_t)(0x20u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }

    /* Retire segments 1..2 and 3..4 during flush, leaving pending eviction (1..4) un-emitted. */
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

    /* Simulate power loss before the producer runs again. */
    mm_buffered_close(bj);
    mm_journal_close(j);

    /* Reopen after reboot; gap (1..4) must be re-derived from scan_medium_index. */
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);

    /* Also simulate power loss AFTER producer staged MM_LOSS_EVICTED in volatile ring
     * without flushing: close before flush, then reopen and append again. */
    memset(payload, 0xCC, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 900u, 2, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 8u); /* still unflushed */
    mm_buffered_close(bj);
    mm_journal_close(j);

    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
    memset(payload, 0xDD, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 3, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 10u);

    /* Now write 4 more records across 2 newer segments (11..12, 13..14) so seq 9
     * (MM_LOSS_EVICTED(1..4)) sits in an OLDER segment while confirmed stays 0. */
    for (uint64_t seg = 0; seg < 2u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = 11u + seg * 2u + k;
            memset(payload, (uint8_t)(0x40u + n), sizeof payload);
            CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 3, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    }
    CHECK(mm_journal_high(j) == 14u);

    /* Reboot again with confirmed == 0 and MM_LOSS_EVICTED(1..4) in an older segment:
     * reopen must find the committed eviction in the older segment and NOT emit a duplicate! */
    mm_buffered_close(bj);
    mm_journal_close(j);
    CHECK(mm_journal_open_multi(&j, &cfg, &mopt) == MM_JOURNAL_OK);
    CHECK(mm_buffered_open(&bj, j, &bopt) == MM_JOURNAL_OK);
    if (use_custom_meta) CHECK(!kvs.saw_unknown_key);

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 9u);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 14u);

    /* Next append must advance high by only 1 (DATA at seq 15, no duplicate LOSS). */
    memset(payload, 0xEE, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1500u, 4, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 15u);

    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, cfg.stream.origin, 0, 0, true};
    uint8_t batch_buf[4096];
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok);
    CHECK(sr.through == 15u && mm_journal_confirmed(j) == 15u && mm_journal_prefix(dest) == 15u);

    uint8_t wire[300];
    size_t used = 0;
    mm_record rec;
    size_t consumed = 0;
    mm_loss loss;
    CHECK(mm_journal_read(dest, 9u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS && rec.seq == 9u);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 4u);

    /* Verify seq 15 is DATA (no duplicate LOSS emitted on reboot). */
    CHECK(mm_journal_read(dest, 15u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA && rec.seq == 15u);

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(ds_dir);
    return 0;
}

static int test_buffered_pending_eviction_survives_reboot(void)
{
    if (run_pending_eviction_reboot_case(false) != 0) return 1;
    if (run_pending_eviction_reboot_case(true) != 0) return 1;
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

    /* Retire segments 1..2 and 3..4 during flush, then producer goes IDLE (no new append). */
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* Idle tick: mm_buffered_flush() on empty ring materializes MM_LOSS_EVICTED(1..4)
     * without requiring any new mm_buffered_append(). */
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 9u);

    uint64_t dstart = 0;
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
    memset(payload, 0xAA, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 10u);

    /* Also test idle producer after a delivery probe discovers a floor-jump gap (11..19). */
    CHECK(mm_buffered_raise_floor(bj, 20u) == MM_JOURNAL_OK);
    memset(payload, 0xBB, sizeof payload);
    CHECK(mm_buffered_append(bj, MM_KIND_DATA, 2000u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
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

static int test_buffered_probe_next_confirmed_cases(void)
{
    /* Case A: fully confirmed missing range [1..4] with from = 1 <= confirmed = 4. */
    char dir_a[128] = "/tmp/mm-buf-pcA-XXXXXX";
    CHECK(mkdtemp(dir_a) != NULL);

    const char *key = "sensor\x1f" "pc\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {506, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options mopt_a = {
        .media = {
            {.dir = dir_a, .segment_bytes = 512, .reclaim_confirmed = true, .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *ja = NULL;
    CHECK(mm_journal_open_multi(&ja, &cfg, &mopt_a) == MM_JOURNAL_OK);

    uint8_t ring[4096];
    mm_buffered_options bopt = {
        .ring_buf = ring,
        .ring_capacity = sizeof ring,
        .high_water_percent = 90,
    };
    mm_buffered_journal *bja = NULL;
    CHECK(mm_buffered_open(&bja, ja, &bopt) == MM_JOURNAL_OK);

    uint8_t payload[200];
    bool need_flush = false;
    for (uint64_t seg = 0; seg < 4u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)n, sizeof payload);
            CHECK(mm_buffered_append(bja, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bja) == MM_JOURNAL_OK);
    }
    /* Confirm through 4 and reclaim segments 1..2 and 3..4. */
    mm_receipt r4 = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, 4u};
    CHECK(mm_journal_confirm(ja, &r4) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(ja) == MM_JOURNAL_OK);

    /* Probing from = 1 (<= confirmed = 4) when 1..4 are reclaimed must NOT return BUSY! */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(ja, 1u, &dstart) == MM_JOURNAL_OK);
    CHECK(dstart == 5u);
    CHECK(mm_buffered_flush(bja) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(ja) == 8u);

    mm_buffered_close(bja);
    mm_journal_close(ja);
    cleanup_test_dir(dir_a);

    /* Case B: partially confirmed missing range [1..4] with confirmed = 2, and a committed
     * MM_LOSS_EVICTED(3..4) already on disk at seq 9 (last_evict_first = 3 > from = 1). */
    char dir_b[128] = "/tmp/mm-buf-pcB-XXXXXX";
    CHECK(mkdtemp(dir_b) != NULL);

    countdown_space cs = {.low_remaining = 0};
    mm_multi_options mopt_b = {
        .media = {
            {.dir = dir_b, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    cfg.stream.origin = 507;
    mm_journal *jb = NULL;
    CHECK(mm_journal_open_multi(&jb, &cfg, &mopt_b) == MM_JOURNAL_OK);
    mm_buffered_journal *bjb = NULL;
    CHECK(mm_buffered_open(&bjb, jb, &bopt) == MM_JOURNAL_OK);

    for (uint64_t seg = 0; seg < 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)n, sizeof payload);
            CHECK(mm_buffered_append(bjb, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    }
    /* Confirm 1..2, then retire 1..2 and 3..4 while flushing 7..8 -> pending is (3..4). */
    mm_receipt r2 = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, 2u};
    CHECK(mm_journal_confirm(jb, &r2) == MM_JOURNAL_OK);
    for (uint64_t n = 7u; n <= 8u; n++) {
        memset(payload, (uint8_t)n, sizeof payload);
        CHECK(mm_buffered_append(bjb, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    /* Materialize MM_LOSS_EVICTED(3..4) at seq 9 (and DATA at seq 10). */
    memset(payload, 0x99, sizeof payload);
    CHECK(mm_buffered_append(bjb, MM_KIND_DATA, 900u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(jb) == 10u);

    /* Now probe from = 1 (<= confirmed = 2, while last_evict_first = 3 > 1):
     * must return OK with dstart = 9 and NOT republish a duplicate eviction! */
    CHECK(mm_journal_delivery_start(jb, 1u, &dstart) == MM_JOURNAL_OK);
    CHECK(dstart == 9u);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(jb) == 10u);

    /* Next append must advance high by only 1 (seq 11 = DATA, no duplicate LOSS). */
    memset(payload, 0xAA, sizeof payload);
    CHECK(mm_buffered_append(bjb, MM_KIND_DATA, 1100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(jb) == 11u);

    mm_buffered_close(bjb);
    mm_journal_close(jb);
    cleanup_test_dir(dir_b);
    return 0;
}

static int test_buffered_two_medium_disjoint_retire_and_primary_through(void)
{
    /* Part A: SD holds 1..2, 5..6, 7..8; Flash holds 3..4 (retained & unconfirmed).
     * Retiring SD 1..2 and 5..6 in one rollover must keep (1..2) and (5..6) separate
     * and never falsely evict Flash's 3..4! */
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
    countdown_space fl_cs = {.low_remaining = 0};
    mm_multi_options mopt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .card_id = cid, .free_space = countdown_free_space, .ctx = &sd_cs},
            {.dir = fl_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &fl_cs},
        },
        .medium_count = 2,
        .failover_threshold = 3,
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

    /* 1) Write seqs 1..2 on SD. */
    for (uint64_t n = 1u; n <= 2u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);

    /* 2) Fail over to Flash and write seqs 3..4 on Flash. */
    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    for (uint64_t n = 3u; n <= 4u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK); /* 3rd strike fails over to Flash & commits 3..4 */
    mm_multi_stats mst;
    CHECK(mm_journal_multi_stats(j, &mst) && mst.active_medium == 1u);

    /* 3) Trust & remount SD, write seqs 5..6 and 7..8 on SD (SD segments: 1..2, 5..6, 7..8). */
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
    CHECK(mm_journal_high(j) == 8u);

    /* 4) Drop SD free space so SD retires BOTH 1..2 AND 5..6 during flush of 9..10,
     *    while Flash STILL holds unconfirmed 3..4 in between! */
    for (uint64_t n = 9u; n <= 10u; n++) {
        memset(payload, (uint8_t)(0x10u + n), sizeof payload);
        CHECK(mm_buffered_append(bj, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    sd_cs.low_remaining = 2;
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &mst) && mst.retired_segments == 2u);

    /* Idle flush materializes BOTH disjoint eviction markers (1..2) and (5..6) separately! */
    CHECK(mm_buffered_flush(bj) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 12u);

    /* Deliver through strict receiver and verify BOTH eviction records AND retained Flash 3..4! */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, ds_dir, &dcfg, true) == MM_JOURNAL_OK);

    strict_drain_ctx sc = {dest, 508, 0, 0, true};
    uint8_t batch_buf[4096];
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, strict_drain_exchange, &sc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sc.monotone_ok && sr.through == 12u && mm_journal_prefix(dest) == 12u);

    /* Verify 11 is MM_LOSS_EVICTED(1..2), 12 is MM_LOSS_EVICTED(5..6), and 3..4 are intact DATA! */
    uint8_t wire[300];
    size_t used = 0;
    mm_record rec;
    size_t consumed = 0;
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
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_DATA && rec.seq == s);
        CHECK(rec.len == sizeof payload && ((const uint8_t *)rec.payload)[0] == (uint8_t)(0x10u + s));
    }

    mm_journal_close(dest);
    mm_buffered_close(bj);
    mm_journal_close(j);
    cleanup_test_dir(sd_dir);
    cleanup_test_dir(fl_dir);
    cleanup_test_dir(ds_dir);

    /* Part B: primary_through guard on held-off SD.
     * Held-off SD has a stale segment with first_seq = 5 (> primary_through = 2),
     * while Flash retires 3..4 and then 5..6, 7..8. Because SD's oldest_seq (5) >
     * primary_through (2), SD is NOT readable at 5 and must NOT raise ev_first to 7. */
    char sd_dir_b[128] = "/tmp/mm-buf-pt-sd-XXXXXX";
    char fl_dir_b[128] = "/tmp/mm-buf-pt-fl-XXXXXX";
    CHECK(mkdtemp(sd_dir_b) && mkdtemp(fl_dir_b));

    cfg.stream.origin = 509;
    uint64_t bad_cid = mm_card_id(0x03, 0x44444444u, 0x1A2);
    countdown_space fl_cs_b = {.low_remaining = 0};
    mm_multi_options mopt_b = {
        .media = {
            {.dir = sd_dir_b, .segment_bytes = 512, .expected = true, .card_id = bad_cid},
            {.dir = fl_dir_b, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .free_space = countdown_free_space, .ctx = &fl_cs_b},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };
    mm_journal *jb = NULL;
    CHECK(mm_journal_open_multi(&jb, &cfg, &mopt_b) == MM_JOURNAL_OK);
    mm_buffered_journal *bjb = NULL;
    CHECK(mm_buffered_open(&bjb, jb, &bopt) == MM_JOURNAL_OK);

    /* Fail over immediately on SD (primary_through = 0, sd_bad = bad_cid), write 1..2 on Flash. */
    barrier_ctl bcb = {.fail_remaining = 3};
    mm_journal_set_barrier(jb, fail_barrier, &bcb);
    for (uint64_t n = 1u; n <= 2u; n++) {
        memset(payload, (uint8_t)n, sizeof payload);
        CHECK(mm_buffered_append(bjb, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_IO);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);

    /* Plant a stale segment 0000000000000005.mms on SD and remount the bad card ->
     * MM_MOUNT_HOLD_OFF sets primary_through = high (2), so SD.oldest_seqs[0] == 5 > 2! */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(jb, true, &unacked) == MM_EJECT_EJECTED);
    char stale_seg[256];
    CHECK(snprintf(stale_seg, sizeof stale_seg, "%s/0000000000000005.mms", sd_dir_b) < (int)sizeof stale_seg);
    FILE *sf = fopen(stale_seg, "wb");
    CHECK(sf != NULL);
    uint8_t shdr[MM_SEGMENT_HEADER_MAX];
    size_t shlen = mm_segment_header(shdr, sizeof shdr, key, strlen(key), 5u, 1u);
    CHECK(shlen > 0u && fwrite(shdr, 1u, shlen, sf) == shlen);
    fclose(sf);
    CHECK(mm_journal_mount_primary(jb, sd_dir_b, bad_cid, NULL, NULL) == MM_MOUNT_HOLD_OFF);
    CHECK(mm_journal_multi_stats(jb, &mst) && mst.primary_held_off && mst.primary_through == 2u);

    /* Write segments 3..4, 5..6, 7..8 on Flash. */
    for (uint64_t seg = 1u; seg <= 3u; seg++) {
        for (uint64_t k = 0; k < 2u; k++) {
            uint64_t n = seg * 2u + k + 1u;
            memset(payload, (uint8_t)n, sizeof payload);
            CHECK(mm_buffered_append(bjb, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
        }
        CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    }

    /* Confirm 1..2, then retire Flash 1..2, 3..4, 5..6 (3 segments) during flush of 9..10.
     * Next, retire 7..8 on another flush. Even though SD has stale 0000000000000005.mms,
     * primary_through == 2 < 5, so Flash retiring 7..8 must emit MM_LOSS_EVICTED(3..8)
     * (subsuming 3..6), NOT (7..8)! */
    mm_receipt rb2 = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, 2u};
    CHECK(mm_journal_confirm(jb, &rb2) == MM_JOURNAL_OK);
    for (uint64_t n = 9u; n <= 10u; n++) {
        memset(payload, (uint8_t)n, sizeof payload);
        CHECK(mm_buffered_append(bjb, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    fl_cs_b.low_remaining = 3;
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK); /* emits MM_LOSS_EVICTED(3..6) at seq 11 */

    for (uint64_t n = 12u; n <= 13u; n++) {
        memset(payload, (uint8_t)n, sizeof payload);
        CHECK(mm_buffered_append(bjb, MM_KIND_DATA, n * 100u, 1, payload, sizeof payload, &need_flush) == MM_JOURNAL_OK);
    }
    fl_cs_b.low_remaining = 1; /* retires Flash 7..8 (oldest=7 > SD's stale 5 > primary_through=2) */
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK);
    CHECK(mm_buffered_flush(bjb) == MM_JOURNAL_OK); /* emits MM_LOSS_EVICTED(3..8) at seq 14 */
    CHECK(mm_journal_high(jb) == 14u);

    CHECK(mm_journal_read(jb, 14u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 3u && loss.last == 8u);

    mm_buffered_close(bjb);
    mm_journal_close(jb);
    cleanup_test_dir(sd_dir_b);
    cleanup_test_dir(fl_dir_b);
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
    if (test_buffered_inflight_multichunk_retire_and_coalesce() != 0) return 1;
    if (test_buffered_pending_eviction_survives_reboot() != 0) return 1;
    if (test_buffered_idle_producer_eviction_drains() != 0) return 1;
    if (test_buffered_probe_next_confirmed_cases() != 0) return 1;
    if (test_buffered_two_medium_disjoint_retire_and_primary_through() != 0) return 1;
    if (test_buffered_blocks_direct_journal_append() != 0) return 1;
    return 0;
}
