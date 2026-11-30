// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/buffered.h"
#include "micromeerschaum/journal.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/sender.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

int main(void)
{
    if (test_buffered_visibility_failover_and_lte_limit() != 0) return 1;
    if (test_missed_loss_inherit_suppresses_when_emit_gap_loss_false() != 0) return 1;
    if (test_missed_loss_inherit_emits_when_emit_gap_loss_true() != 0) return 1;
    if (test_missed_loss_explicit_suppress_overrides_emit_gap_loss_true() != 0) return 1;
    if (test_missed_loss_explicit_emit_overrides_emit_gap_loss_false() != 0) return 1;
    if (test_missed_loss_invalid_enum_rejected() != 0) return 1;
    if (test_missed_loss_over_volume_journal() != 0) return 1;
    return 0;
}
