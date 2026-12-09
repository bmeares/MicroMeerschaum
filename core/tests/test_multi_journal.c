// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/buffered.h"
#include "micromeerschaum/journal.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/sender.h"
#include "../storage/multi.h"

mm_multi *mm_journal_multi_handle(mm_journal *j);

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
    size_t allocs;
    size_t frees;
    size_t live;
} alloc_tracker;

static void *t_alloc(void *ctx, size_t n)
{
    alloc_tracker *t = ctx;
    t->allocs++;
    t->live++;
    return malloc(n);
}
static void *t_realloc(void *ctx, void *p, size_t n)
{
    alloc_tracker *t = ctx;
    if (!p) { t->allocs++; t->live++; }
    return realloc(p, n);
}
static void t_free(void *ctx, void *p)
{
    alloc_tracker *t = ctx;
    if (p) { t->frees++; t->live--; }
    free(p);
}

typedef struct {
    int fail_remaining;
    int calls;
} barrier_ctl;

static int fail_barrier(int fd, void *ctx)
{
    barrier_ctl *b = ctx;
    b->calls++;
    if (b->fail_remaining > 0) {
        b->fail_remaining--;
        errno = EIO;
        return -1;
    }
    return fsync(fd);
}

typedef struct {
    int fail_pairs_remaining; /* Odd calls (header sync) succeed; even calls (first record sync) fail. */
    int calls;
} second_sync_fail_ctl;

static int fail_second_sync_barrier(int fd, void *ctx)
{
    second_sync_fail_ctl *b = ctx;
    b->calls++;
    if (b->fail_pairs_remaining > 0 && (b->calls % 2) == 0) {
        b->fail_pairs_remaining--;
        errno = EIO;
        return -1;
    }
    return fsync(fd);
}

typedef struct {
    uint64_t total;
    uint64_t free_bytes;
} fake_space;

static bool fake_free_space(void *ctx, uint64_t *total, uint64_t *free_bytes)
{
    fake_space *s = ctx;
    *total = s->total;
    *free_bytes = s->free_bytes;
    return true;
}

typedef struct {
    mm_journal *dest;
    uint64_t sender;
    size_t max_seen_batch;
} loopback_ctx;

static mm_journal_status loopback_exchange(void *ctx, const uint8_t *data, size_t len,
                                           uint8_t *reply, size_t cap, size_t *reply_len)
{
    loopback_ctx *lc = ctx;
    if (len > lc->max_seen_batch) lc->max_seen_batch = len;
    return mm_peer_receive(lc->dest, lc->sender, data, len, reply, cap, reply_len);
}

static void make_dir(char out[128], const char *tag)
{
    snprintf(out, 128, "/tmp/mm-multi-%s-XXXXXX", tag);
    char *r = mkdtemp(out);
    (void)r;
}

static int test_failover_cid_holdoff_and_multimedium_read(void)
{
    char sd_dir[128], flash_dir[128], dest_dir[128];
    make_dir(sd_dir, "sd");
    make_dir(flash_dir, "flash");
    make_dir(dest_dir, "dest");

    alloc_tracker tr = {0};
    mm_allocator alloc = {t_alloc, t_realloc, t_free, &tr};
    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {101, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid_bad = mm_card_id(0x03, 0x12345678u, 0x1A2);
    uint64_t cid_good = mm_card_id(0x03, 0x87654321u, 0x1A3);

    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 4096, .min_free_percent = 25,
             .reclaim_confirmed = false, .expected = true, .card_id = cid_bad},
            {.dir = flash_dir, .segment_bytes = 2048, .min_free_percent = 25,
             .reclaim_confirmed = true, .expected = true},
        },
        .medium_count = 2,
        .allocator = &alloc,
        .failover_threshold = 3,
        .skip_waits = 3,
        .emit_gap_loss = true,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(tr.allocs > 0u);

    /* Write 3 records to SD (seqs 1..3). */
    for (int i = 1; i <= 3; i++) {
        uint8_t p[39];
        memset(p, (uint8_t)i, sizeof p);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, (uint64_t)i * 1000u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == (uint64_t)i);
    }

    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && !st.primary_held_off);

    /* Inject 3 consecutive fsync failures -> failover to flash + CID marked bad. */
    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    uint8_t p[39];
    memset(p, 4, sizeof p);
    uint64_t seq = 0;
    CHECK(mm_journal_append(j, MM_KIND_DATA, 4000u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 4000u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 4000u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 1u && st.primary_held_off && st.primary_through == 3u && st.write_errors == 3u);

    /* Now writes land on flash (seqs 4..6). */
    for (int i = 4; i <= 6; i++) {
        memset(p, (uint8_t)i, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, (uint64_t)i * 1000u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == (uint64_t)i);
    }

    /* Unified multi-medium delivery: mm_send_window reads 1..3 from SD and 4..6 from flash! */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);
    loopback_ctx lc = {dest, 101, 0};
    uint8_t batch_buf[4096];
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, loopback_exchange, &lc, batch_buf, sizeof batch_buf, 10, &sr) == MM_JOURNAL_OK);
    CHECK(sr.through == 6u && mm_journal_confirmed(j) == 6u && mm_journal_prefix(dest) == 6u);
    mm_journal_close(dest);

    /* Reopen with SAME bad CID -> held off on flash automatically. */
    mm_journal_close(j);
    CHECK(tr.live == 0u);
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 1u && st.primary_held_off && st.next_seq == 7u && st.confirmed == 6u);

    /* Reopen with DIFFERENT card CID -> bad mark clears and writes resume on SD! */
    mm_journal_close(j);
    opt.media[0].card_id = cid_good;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && !st.primary_held_off);

    /* Hot-swap eject/mount and sequence floor jump. */
    CHECK(mm_journal_append(j, MM_KIND_DATA, 7000u, 2, p, sizeof p, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 7u);
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, false, &unacked) == MM_EJECT_UNACKED && unacked == 1u);
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    CHECK(mm_journal_multi_stats(j, &st) && st.primary_ejected && !st.primary_mounted);

    /* Raise floor to 500 -> next append is seq 500 in a fresh segment. */
    CHECK(mm_journal_raise_floor(j, 500u) == MM_JOURNAL_OK);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 8000u, 2, p, sizeof p, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 500u);

    /* Delivery start at 7 sees missing 7..499, accounts for it via MM_LOSS_EVICTED. */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 7u, &dstart) == MM_JOURNAL_OK);
    CHECK(dstart == 501u); /* eviction declaration covering 7..499 */
    uint8_t evbuf[128];
    size_t evlen = 0;
    CHECK(mm_journal_read(j, dstart, evbuf, sizeof evbuf, &evlen) == MM_JOURNAL_OK);
    mm_record evrec;
    size_t evused = 0;
    mm_loss evloss;
    CHECK(mm_record_decode(evbuf, evlen, &evrec, &evused) == MM_OK && evrec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(evrec.payload, evrec.len, evrec.seq, &evloss) == MM_OK);
    CHECK(evloss.kind == MM_LOSS_EVICTED && evloss.first == 7u && evloss.last == 499u);

    /* Mount new primary card again. */
    CHECK(mm_journal_mount_primary(j, sd_dir, cid_good, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_journal_multi_stats(j, &st) && st.active_medium == 0u && st.primary_mounted);

    mm_journal_close(j);
    CHECK(tr.live == 0u);
    return 0;
}

static int test_skip_holdback_and_free_space_retire(void)
{
    char sd_dir[128], flash_dir[128];
    make_dir(sd_dir, "sd2");
    make_dir(flash_dir, "fl2");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {202, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };

    /* Simulate expected SD unmounted while flash has seqs 10..12. */
    mm_multi_options opt = {
        .media = {
            {.dir = NULL, .segment_bytes = 2048, .expected = true},
            {.dir = flash_dir, .segment_bytes = 2048, .reclaim_confirmed = true, .expected = true},
        },
        .medium_count = 2,
        .skip_waits = 3,
        .initial_floor = 10,
        .emit_gap_loss = false,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    uint8_t p[16] = {1};
    uint64_t seq = 0;
    CHECK(mm_journal_append(j, MM_KIND_DATA, 100, 1, p, sizeof p, &seq) == MM_JOURNAL_OK && seq == 10u);

    /* Asking for seq 5 waits 2 times (BUSY) because expected SD is absent, then skips on 3rd try! */
    uint64_t got = 0;
    CHECK(mm_journal_next(j, 5u, &got) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_next(j, 5u, &got) == MM_JOURNAL_BUSY);
    CHECK(mm_journal_next(j, 5u, &got) == MM_JOURNAL_OK && got == 10u);
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st) && st.skipped_seqs == 5u);
    mm_journal_close(j);

    /* Test 25% free-space retirement on a small segment limit. */
    fake_space space = {.total = 1000, .free_bytes = 500};
    mm_multi_options ropt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .free_space = fake_free_space, .ctx = &space},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    CHECK(mm_journal_open_multi(&j, &cfg, &ropt) == MM_JOURNAL_OK);
    uint8_t big[200] = {7};
    for (int i = 0; i < 6; i++) {
        if (i == 4) space.free_bytes = 100; /* drop below 25% -> retire oldest on next roll */
        CHECK(mm_journal_append(j, MM_KIND_DATA, (uint64_t)i * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        if (i == 5) space.free_bytes = 500;
    }
    CHECK(mm_journal_multi_stats(j, &st) && st.retired_segments >= 1u);
    mm_journal_close(j);
    return 0;
}

static int test_o1_stats_fields_and_open_failure_cleanup(void)
{
    char sd_dir[128], fl_dir[128];
    make_dir(sd_dir, "stats-sd");
    make_dir(fl_dir, "stats-fl");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {301, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true,
             .card_id = mm_card_id(0x03, 0x11111111u, 0x1A2)},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.high == 0u && st.primary_failures == 0u);
    CHECK(st.segment_count == 0u && st.oldest_seq == 0u && st.segment_bytes == 0u);

    /* 47 B header + 2 * (32 B + 200 B) = 511 B <= 512 B -> 2 records per segment. */
    uint8_t big[200];
    memset(big, 0x5A, sizeof big);
    uint64_t seq = 0;
    for (int i = 1; i <= 6; i++) {
        CHECK(mm_journal_append(j, MM_KIND_DATA, (uint64_t)i * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == (uint64_t)i);
    }
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.high == 6u && st.next_seq == 7u && st.primary_failures == 0u);
    CHECK(st.segment_count == 3u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    /* Fail 2 consecutive rollovers (below failover_threshold = 3): stray empty
     * segment files must be unlinked and primary_failures must track strikes. */
    barrier_ctl bc = {.fail_remaining = 2};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.primary_failures == 1u && st.write_errors == 1u && st.active_medium == 0u);
    CHECK(st.high == 6u && st.segment_count == 3u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.primary_failures == 2u && st.write_errors == 2u && st.active_medium == 0u);
    CHECK(st.high == 6u && st.segment_count == 3u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    /* 3rd attempt succeeds: resets primary_failures and creates segment 7. */
    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 7u);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.primary_failures == 0u && st.high == 7u);
    CHECK(st.segment_count == 4u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    /* Close and reopen: boot scan_medium_index must match in-memory counters exactly. */
    mm_journal_close(j);
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.high == 7u && st.primary_failures == 0u);
    CHECK(st.segment_count == 4u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    /* Eject primary -> active moves to fallback (0 segments), write seq 8 on fallback,
     * then remount primary -> primary index is rescanned accurately. */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 1u && st.segment_count == 0u && st.oldest_seq == 0u && st.segment_bytes == 0u);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 800u, 2, big, sizeof big, &seq) == MM_JOURNAL_OK && seq == 8u);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.high == 8u && st.segment_count == 1u && st.oldest_seq == 8u && st.segment_bytes == 0u);

    CHECK(mm_journal_mount_primary(j, sd_dir, opt.media[0].card_id, NULL, NULL) == MM_MOUNT_JOURNAL);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && st.high == 8u);
    CHECK(st.segment_count == 4u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    mm_journal_close(j);
    return 0;
}

static int test_multi_usage_report(void)
{
    char sd_dir[128], fl_dir[128], single_dir[128];
    make_dir(sd_dir, "usage-sd");
    make_dir(fl_dir, "usage-fl");
    make_dir(single_dir, "usage-single");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {302, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };

    /* Non-multi journal must return false. */
    mm_journal *single = NULL;
    CHECK(mm_journal_open(&single, single_dir, &cfg, true) == MM_JOURNAL_OK);
    mm_multi_usage u;
    CHECK(!mm_journal_multi_usage(NULL, 0, &u));
    CHECK(!mm_journal_multi_usage(single, 0, &u));
    mm_journal_close(single);

    /* Multi journal with 2 media: primary initially unmounted. */
    mm_multi_options opt = {
        .media = {
            {.dir = NULL, .segment_bytes = 512, .expected = true},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(!mm_journal_multi_usage(j, 0, NULL));
    CHECK(!mm_journal_multi_usage(j, 0, &u)); /* primary unmounted */
    CHECK(!mm_journal_multi_usage(j, 2, &u)); /* out of range */
    CHECK(mm_journal_multi_usage(j, 1, &u));
    CHECK(u.segment_count == 0u && u.segment_bytes == 0u && u.oldest_seq == 0u && u.newest_seq == 0u);

    /* Mount primary and write 5 x 200 B payload records:
     * 47 B header + 2 * 232 B = 511 B (segs 1 and 3), 47 + 232 = 279 B (seg 5). Total = 1301 B. */
    CHECK(mm_journal_mount_primary(j, sd_dir, mm_card_id(1, 2, 3), NULL, NULL) == MM_MOUNT_JOURNAL);
    uint8_t big[200];
    memset(big, 0x3C, sizeof big);
    uint64_t seq = 0;
    for (int i = 1; i <= 5; i++) {
        CHECK(mm_journal_append(j, MM_KIND_DATA, (uint64_t)i * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == (uint64_t)i);
    }
    CHECK(mm_journal_multi_usage(j, 0, &u));
    CHECK(u.segment_count == 3u && u.segment_bytes == 1301u && u.oldest_seq == 1u && u.newest_seq == 5u);

    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 3u && st.oldest_seq == 1u && st.segment_bytes == 0u);

    /* Eject primary -> medium 0 usage returns false; write seq 6 on fallback -> 279 B. */
    uint64_t unacked = 0;
    CHECK(mm_journal_eject_primary(j, true, &unacked) == MM_EJECT_EJECTED);
    CHECK(!mm_journal_multi_usage(j, 0, &u));
    CHECK(mm_journal_append(j, MM_KIND_DATA, 600u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK && seq == 6u);
    CHECK(mm_journal_multi_usage(j, 1, &u));
    CHECK(u.segment_count == 1u && u.segment_bytes == 279u && u.oldest_seq == 6u && u.newest_seq == 6u);

    mm_journal_close(j);
    return 0;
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

static int test_retire_cross_medium_eviction_accuracy(void)
{
    char sd_dir[128], fl_dir[128];
    make_dir(sd_dir, "xret-sd");
    make_dir(fl_dir, "xret-fl");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {303, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x22222222u, 0x1A2);
    fake_space sd_space = {.total = 1000u, .free_bytes = 800u};

    /* 47 B header + 50 * (32 B + 39 B) = 3597 B <= 3600 B; 51st record rolls over. */
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 3600, .min_free_percent = 25,
             .expected = true, .card_id = cid, .free_space = fake_free_space, .ctx = &sd_space},
            {.dir = fl_dir, .segment_bytes = 4096, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* 1) Write seqs 1..50 to primary SD (1 segment: first=1). */
    uint8_t p[39];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 50; s++) {
        memset(p, (uint8_t)s, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* 2) Fail over to fallback flash and write seqs 51..100 (1 segment: first=51). */
    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    memset(p, 51, sizeof p);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 5100u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 5100u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 5100u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st) && st.active_medium == 1u);

    for (uint64_t s = 51; s <= 100; s++) {
        memset(p, (uint8_t)s, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* 3) Trust and remount primary SD, then write seqs 101..150 (2nd segment on SD: first=101). */
    CHECK(mm_journal_trust_primary(j));
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, fake_free_space, &sd_space) == MM_MOUNT_JOURNAL);
    for (uint64_t s = 101; s <= 150; s++) {
        memset(p, (uint8_t)s, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && st.segment_count == 2u && st.oldest_seq == 1u);

    /* 4) Drop SD free space below 25% and append seq 151 -> retires SD segment 1..50 only. */
    sd_space.free_bytes = 100u;
    memset(p, 151, sizeof p);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 15100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 151u);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.retired_segments == 1u);
    CHECK(st.segment_count == 2u && st.oldest_seq == 101u && st.high == 152u);

    /* Verify MM_LOSS_EVICTED covers 1..50 (NOT 1..100). */
    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 152u);
    uint8_t buf[128];
    size_t len = 0;
    CHECK(mm_journal_read(j, dstart, buf, sizeof buf, &len) == MM_JOURNAL_OK);
    mm_record rec;
    size_t used = 0;
    mm_loss loss;
    CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 50u);

    /* Seqs 1..50 are gone; seqs 51..100 remain readable from flash; 101..151 from SD. */
    for (uint64_t s = 1; s <= 50; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_NOT_FOUND);
    }
    for (uint64_t s = 51; s <= 151; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s && rec.len == sizeof p);
        CHECK(((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }

    mm_journal_close(j);
    return 0;
}

static int test_retire_cache_refill_over_16(void)
{
    char sd_dir[128];
    make_dir(sd_dir, "ret16");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {304, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    countdown_space cs = {.low_remaining = 0};
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .free_space = countdown_free_space, .ctx = &cs},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* 2 records per 512 B segment -> 50 records = 25 segments (first_seq 1, 3, ..., 49). */
    uint8_t big[200];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 50; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 25u && st.oldest_seq == 1u && st.retired_segments == 0u);

    /* Force 20 consecutive retirements in one rollover (exceeds 16-entry cache). */
    cs.low_remaining = 20;
    memset(big, 51, sizeof big);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 5100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 51u);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.retired_segments == 20u);
    CHECK(st.segment_count == 6u && st.oldest_seq == 41u && st.high == 52u);

    mm_multi_usage u;
    CHECK(mm_journal_multi_usage(j, 0, &u));
    CHECK(u.segment_count == 6u && u.oldest_seq == 41u && u.newest_seq == 51u);

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 52u);
    uint8_t buf[300];
    size_t len = 0;
    CHECK(mm_journal_read(j, dstart, buf, sizeof buf, &len) == MM_JOURNAL_OK);
    mm_record rec;
    size_t used = 0;
    mm_loss loss;
    CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 40u);

    for (uint64_t s = 1; s <= 40; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_NOT_FOUND);
    }
    for (uint64_t s = 41; s <= 51; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }

    mm_journal_close(j);
    return 0;
}

static int test_reclaim_updates_stats_and_cache(void)
{
    char sd_dir[128];
    make_dir(sd_dir, "reclaim");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {305, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .reclaim_confirmed = true},
        },
        .medium_count = 1,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* 2 records per 512 B segment -> 44 records = 22 segments (first_seq 1, 3, ..., 43). */
    uint8_t big[200];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 44; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 22u && st.oldest_seq == 1u && st.high == 44u);

    /* Confirm through 35 (first record of segment 18: 35..36).
     * Segments 1..17 (seqs 1..34) must be reclaimed; segment 18..22 (5 segs) survive. */
    mm_receipt rcpt = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, 35u};
    CHECK(mm_journal_confirm(j, &rcpt) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(j) == MM_JOURNAL_OK);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 5u && st.oldest_seq == 35u && st.confirmed == 35u);
    mm_multi_usage u;
    CHECK(mm_journal_multi_usage(j, 0, &u));
    CHECK(u.segment_count == 5u && u.oldest_seq == 35u && u.newest_seq == 43u);

    uint8_t buf[300];
    size_t len = 0;
    for (uint64_t s = 1; s <= 34; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_NOT_FOUND);
    }
    for (uint64_t s = 35; s <= 44; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        mm_record rec;
        size_t used = 0;
        CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK);
        CHECK(rec.seq == s && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }

    /* Confirm through 36 (now boundary segment 18 is fully confirmed -> 4 segs remain). */
    rcpt.through = 36u;
    CHECK(mm_journal_confirm(j, &rcpt) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(j) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 4u && st.oldest_seq == 37u);
    CHECK(mm_journal_read(j, 35u, buf, sizeof buf, &len) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_read(j, 36u, buf, sizeof buf, &len) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_read(j, 37u, buf, sizeof buf, &len) == MM_JOURNAL_OK);

    /* Confirm through 44 (active open segment 43..44 must be kept). */
    rcpt.through = 44u;
    CHECK(mm_journal_confirm(j, &rcpt) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(j) == MM_JOURNAL_OK);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 1u && st.oldest_seq == 43u);
    CHECK(mm_journal_multi_usage(j, 0, &u));
    CHECK(u.segment_count == 1u && u.oldest_seq == 43u && u.newest_seq == 43u);
    CHECK(mm_journal_read(j, 43u, buf, sizeof buf, &len) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(j, 44u, buf, sizeof buf, &len) == MM_JOURNAL_OK);

    /* Append seq 45 (rolls over to new segment 45) -> cache stays coherent (count=2, oldest=43). */
    memset(big, 45, sizeof big);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 4500u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK && seq == 45u);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 2u && st.oldest_seq == 43u);

    mm_journal_close(j);
    return 0;
}

static int test_reader_cross_segment_and_bounds(void)
{
    CHECK(sizeof(mm_journal_reader) <= 72u);

    /* Safe handling of NULL, zero-initialized, and idempotent close. */
    mm_journal_reader zr = {0};
    uint8_t tmp[64];
    size_t used = 99;
    CHECK(mm_journal_reader_read(NULL, 1, tmp, sizeof tmp, &used) == MM_JOURNAL_INVALID);
    CHECK(used == 0u);
    CHECK(mm_journal_reader_read(&zr, 1, tmp, sizeof tmp, &used) == MM_JOURNAL_INVALID);
    CHECK(mm_journal_reader_read(&zr, 1, tmp, sizeof tmp, NULL) == MM_JOURNAL_INVALID);
    mm_journal_reader_close(NULL);
    mm_journal_reader_close(&zr);
    mm_journal_reader_close(&zr);

    char sd_dir[128];
    make_dir(sd_dir, "rdr-seg");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {310, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    /* 47 B header + 3 * (32 B + 100 B) = 443 B <= 512 B -> 3 records per segment. */
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512},
        },
        .medium_count = 1,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* Write seqs 1..12 across 4 segments (1..3, 4..6, 7..9, 10..12),
     * then jump floor to 20 and write seqs 20..22 (leaving gap 13..19). */
    uint8_t payload[100];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 12; s++) {
        memset(payload, (uint8_t)s, sizeof payload);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    CHECK(mm_journal_raise_floor(j, 20u) == MM_JOURNAL_OK);
    for (uint64_t s = 20; s <= 22; s++) {
        memset(payload, (uint8_t)s, sizeof payload);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    mm_journal_reader r;
    mm_journal_reader_init(&r, j);

    /* Invalid args on live reader. */
    CHECK(mm_journal_reader_read(&r, 0, tmp, sizeof tmp, &used) == MM_JOURNAL_INVALID);
    CHECK(mm_journal_reader_read(&r, 1, NULL, 10, &used) == MM_JOURNAL_INVALID);

    /* Consecutive cross-segment read 1..12. */
    uint8_t buf[256];
    for (uint64_t s = 1; s <= 12; s++) {
        size_t len = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(buf, len, &rec, &consumed) == MM_OK && consumed == len);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s && rec.len == sizeof payload);
        CHECK(((const uint8_t *)rec.payload)[0] == (uint8_t)s);
        CHECK(((const uint8_t *)rec.payload)[sizeof payload - 1] == (uint8_t)s);
    }

    /* Gap seqs 13..19 -> MM_JOURNAL_NOT_FOUND. */
    for (uint64_t s = 13; s <= 19; s++) {
        size_t len = 123;
        CHECK(mm_journal_reader_read(&r, s, buf, sizeof buf, &len) == MM_JOURNAL_NOT_FOUND);
        CHECK(len == 0u);
    }

    /* Post-gap seqs 20..22 -> MM_JOURNAL_OK. */
    for (uint64_t s = 20; s <= 22; s++) {
        size_t len = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(buf, len, &rec, &consumed) == MM_OK);
        CHECK(rec.seq == s && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }

    /* Past high -> MM_JOURNAL_NOT_FOUND. */
    CHECK(mm_journal_reader_read(&r, 23u, buf, sizeof buf, &used) == MM_JOURNAL_NOT_FOUND);
    CHECK(used == 0u);

    /* Backwards read inside same segment and earlier segment still works. */
    CHECK(mm_journal_reader_read(&r, 20u, buf, sizeof buf, &used) == MM_JOURNAL_OK);
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_record_decode(buf, used, &rec, &consumed) == MM_OK && rec.seq == 20u);
    CHECK(mm_journal_reader_read(&r, 5u, buf, sizeof buf, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(buf, used, &rec, &consumed) == MM_OK && rec.seq == 5u);

    mm_journal_reader_close(&r);
    mm_journal_reader_close(&r); /* idempotent */

    /* After close, cursor was flushed back so mm_journal_read sees seq 6 cleanly. */
    CHECK(mm_journal_read(j, 6u, buf, sizeof buf, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(buf, used, &rec, &consumed) == MM_OK && rec.seq == 6u);

    mm_journal_close(j);
    return 0;
}

static int test_reader_too_small_retry(void)
{
    char sd_dir[128];
    make_dir(sd_dir, "rdr-small");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {311, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512},
        },
        .medium_count = 1,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* Variable-sized records spanning multiple 512 B segments: payloads of 40, 80, 120, 160, 200, 60 B. */
    const uint32_t lens[] = {40, 80, 120, 160, 200, 60};
    uint8_t p[200];
    uint64_t seq = 0;
    for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        memset(p, (uint8_t)(0x40u + i), lens[i]);
        CHECK(mm_journal_append(j, MM_KIND_DATA, (uint64_t)(i + 1) * 100u, 1,
                                p, lens[i], &seq) == MM_JOURNAL_OK);
        CHECK(seq == i + 1u);
    }

    mm_journal_reader r;
    mm_journal_reader_init(&r, j);

    uint8_t buf[256];
    for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        uint64_t s = i + 1u;
        size_t expected = MM_RECORD_HEADER_SIZE + lens[i];
        size_t need = 0;

        /* 1) Size probe with NULL, 0 returns MM_JOURNAL_TOO_SMALL and exact size. */
        CHECK(mm_journal_reader_read(&r, s, NULL, 0, &need) == MM_JOURNAL_TOO_SMALL);
        CHECK(need == expected);

        /* 2) Buffer 1 byte too small returns MM_JOURNAL_TOO_SMALL without advancing past seq. */
        need = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, expected - 1u, &need) == MM_JOURNAL_TOO_SMALL);
        CHECK(need == expected);

        /* 3) Exact-sized retry on the SAME open reader succeeds and decodes identically. */
        need = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, expected, &need) == MM_JOURNAL_OK);
        CHECK(need == expected);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(buf, need, &rec, &consumed) == MM_OK && consumed == expected);
        CHECK(rec.seq == s && rec.len == lens[i]);
        CHECK(((const uint8_t *)rec.payload)[0] == (uint8_t)(0x40u + i));
        CHECK(((const uint8_t *)rec.payload)[lens[i] - 1u] == (uint8_t)(0x40u + i));
    }

    /* Stop mid-stream on MM_JOURNAL_TOO_SMALL, close reader, and verify cursor flush allows
     * a fresh reader (and mm_journal_read) to read the exact record that triggered TOO_SMALL. */
    size_t need = 0;
    CHECK(mm_journal_reader_read(&r, 4u, buf, 16u, &need) == MM_JOURNAL_TOO_SMALL);
    CHECK(need == MM_RECORD_HEADER_SIZE + lens[3]);
    mm_journal_reader_close(&r);

    mm_journal_reader r2;
    mm_journal_reader_init(&r2, j);
    CHECK(mm_journal_reader_read(&r2, 4u, buf, need, &need) == MM_JOURNAL_OK);
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_record_decode(buf, need, &rec, &consumed) == MM_OK && rec.seq == 4u);
    CHECK(mm_journal_reader_read(&r2, 5u, buf, sizeof buf, &need) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(buf, need, &rec, &consumed) == MM_OK && rec.seq == 5u);
    mm_journal_reader_close(&r2);

    mm_journal_close(j);
    return 0;
}

static int test_reader_cross_medium_failover_and_remount(void)
{
    char sd_dir[128], fl_dir[128], dest_dir[128];
    make_dir(sd_dir, "rdr-xm-sd");
    make_dir(fl_dir, "rdr-xm-fl");
    make_dir(dest_dir, "rdr-xm-dst");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {312, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x33333333u, 0x1A2);
    /* 47 B header + 3 * (32 + 100) = 443 B <= 512 B -> 3 records per segment. */
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .expected = true, .card_id = cid},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    uint8_t p[100];
    uint64_t seq = 0;
    /* 1) Write seqs 1..6 to primary SD (2 segments: 1..3, 4..6). */
    for (uint64_t s = 1; s <= 6; s++) {
        memset(p, (uint8_t)s, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* 2) Trigger failover to fallback flash and write seqs 7..12 (2 segments: 7..9, 10..12). */
    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    memset(p, 7, sizeof p);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, p, sizeof p, &seq) == MM_JOURNAL_IO);

    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st) && st.active_medium == 1u && st.primary_through == 6u);
    for (uint64_t s = 7; s <= 12; s++) {
        memset(p, (uint8_t)s, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* Stream 1..12 across SD -> flash boundary while primary_through == 6. */
    mm_journal_reader r;
    mm_journal_reader_init(&r, j);
    uint8_t buf[256];
    for (uint64_t s = 1; s <= 12; s++) {
        size_t len = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(buf, len, &rec, &consumed) == MM_OK && consumed == len);
        CHECK(rec.seq == s && rec.len == sizeof p && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }
    mm_journal_reader_close(&r);

    /* 3) Trust and remount primary SD, write seqs 13..18 on SD (interleaved SD -> flash -> SD). */
    CHECK(mm_journal_trust_primary(j));
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);
    for (uint64_t s = 13; s <= 18; s++) {
        memset(p, (uint8_t)s, sizeof p);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* Stream 1..18 through one reader: SD(1..6) -> flash(7..12) -> SD(13..18). */
    mm_journal_reader_init(&r, j);
    for (uint64_t s = 1; s <= 18; s++) {
        size_t len = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(buf, len, &rec, &consumed) == MM_OK && consumed == len);
        CHECK(rec.seq == s && rec.len == sizeof p && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }
    size_t past = 42;
    CHECK(mm_journal_reader_read(&r, 19u, buf, sizeof buf, &past) == MM_JOURNAL_NOT_FOUND && past == 0u);
    mm_journal_reader_close(&r);

    /* Deliver 1..18 via mm_send_window with a tight batch buffer forcing multiple batches
     * across segments and media (exercises mm_peer_batch + TOO_SMALL break + reader close). */
    mm_journal_config dcfg = cfg;
    dcfg.mode = MM_JOURNAL_RECEIVER;
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);
    loopback_ctx lc = {dest, 312, 0};
    uint8_t batch_buf[512]; /* fits ~3 records per batch -> 6 batches */
    mm_send_result sr = {0};
    CHECK(mm_send_window(j, 5460545, loopback_exchange, &lc, batch_buf, sizeof batch_buf, 16, &sr) == MM_JOURNAL_OK);
    CHECK(sr.through == 18u && sr.batches >= 5u && mm_journal_prefix(dest) == 18u);

    mm_journal_close(dest);
    mm_journal_close(j);
    return 0;
}

static int test_failed_new_segment_write_no_stray_or_drift(void)
{
    char sd_dir[128], fl_dir[128];
    make_dir(sd_dir, "failseg-sd");
    make_dir(fl_dir, "failseg-fl");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {320, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x44444444u, 0x1A2);
    fake_space sd_space = {.total = 1000u, .free_bytes = 800u};
    /* 47 B header + 2 * (32 B + 200 B) = 511 B <= 512 B -> 2 records per segment. */
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .expected = true, .card_id = cid, .free_space = fake_free_space, .ctx = &sd_space},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* Fill segment 1 on primary SD with seqs 1..2. */
    uint8_t big[200];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 2; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* Fail record sync on a freshly opened segment (header sync succeeds, record sync fails)
     * 3 consecutive times -> triggers failover without leaving a stray empty segment or index drift. */
    second_sync_fail_ctl bc = {.fail_pairs_remaining = 3};
    mm_journal_set_barrier(j, fail_second_sync_barrier, &bc);
    memset(big, 3, sizeof big);

    mm_multi_stats st;
    mm_multi_usage u;
    for (uint32_t strike = 1; strike <= 2; strike++) {
        CHECK(mm_journal_append(j, MM_KIND_DATA, 300u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
        CHECK(mm_journal_multi_stats(j, &st));
        CHECK(st.active_medium == 0u && st.primary_failures == strike && st.high == 2u);
        CHECK(st.segment_count == 1u && st.oldest_seq == 1u);
        CHECK(mm_journal_multi_usage(j, 0, &u));
        CHECK(u.segment_count == 1u && u.oldest_seq == 1u && u.newest_seq == 1u);
    }

    /* 3rd strike triggers failover to fallback flash. */
    CHECK(mm_journal_append(j, MM_KIND_DATA, 300u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
    CHECK(bc.calls == 6);
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 1u && st.primary_held_off && st.primary_through == 2u);
    CHECK(mm_journal_multi_usage(j, 0, &u));
    CHECK(u.segment_count == 1u && u.oldest_seq == 1u && u.newest_seq == 1u);

    /* Write seqs 3..4 on fallback flash. */
    for (uint64_t s = 3; s <= 4; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* Trust & remount primary SD, write seqs 5..6 on SD (segment 5). */
    CHECK(mm_journal_trust_primary(j));
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, fake_free_space, &sd_space) == MM_MOUNT_JOURNAL);
    for (uint64_t s = 5; s <= 6; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && st.segment_count == 2u && st.oldest_seq == 1u);

    /* Retire oldest segment on SD (1..2) -> must NOT falsely evict 3..4 on fallback! */
    sd_space.free_bytes = 100u;
    memset(big, 7, sizeof big);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 700u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 7u);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.retired_segments == 1u && st.segment_count == 2u && st.oldest_seq == 5u && st.high == 8u);

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 1u, &dstart) == MM_JOURNAL_OK && dstart == 8u);
    uint8_t buf[300];
    size_t len = 0;
    CHECK(mm_journal_read(j, dstart, buf, sizeof buf, &len) == MM_JOURNAL_OK);
    mm_record rec;
    size_t used = 0;
    mm_loss loss;
    CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK && rec.kind == MM_KIND_LOSS);
    CHECK(mm_loss_decode(rec.payload, rec.len, rec.seq, &loss) == MM_OK);
    CHECK(loss.kind == MM_LOSS_EVICTED && loss.first == 1u && loss.last == 2u);

    for (uint64_t s = 3; s <= 7; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }

    mm_journal_close(j);
    return 0;
}

static int write_empty_header_segment(const char *dir, const char *key, size_t key_len,
                                      uint64_t first_seq, uint32_t boot)
{
    char path[320];
    int n = snprintf(path, sizeof path, "%s/%016llx.mms", dir, (unsigned long long)first_seq);
    if (n <= 0 || (size_t)n >= sizeof path) return -1;
    uint8_t header[MM_SEGMENT_HEADER_MAX];
    size_t hlen = mm_segment_header(header, sizeof header, key, key_len, first_seq, boot);
    if (!hlen) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    bool ok = fwrite(header, 1u, hlen, f) == hlen && fflush(f) == 0;
    if (fclose(f) != 0) ok = false;
    return ok ? 0 : -1;
}

static int test_retire_crash_left_duplicate_first_seq_no_false_eviction(void)
{
    char sd_dir[128], fl_dir[128];
    make_dir(sd_dir, "dup-sd");
    make_dir(fl_dir, "dup-fl");

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {321, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    uint64_t cid = mm_card_id(0x03, 0x55555555u, 0x1A2);
    fake_space sd_space = {.total = 1000u, .free_bytes = 800u};
    mm_multi_options opt = {
        .media = {
            {.dir = sd_dir, .segment_bytes = 512, .min_free_percent = 25,
             .reclaim_confirmed = true, .expected = true, .card_id = cid,
             .free_space = fake_free_space, .ctx = &sd_space},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
        .failover_threshold = 3,
        .emit_gap_loss = true,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* 1) Write seqs 1..2 on primary SD (seg 1), confirm through 2. */
    uint8_t big[200];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 2; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
    }
    mm_receipt rcpt = {cfg.stream, cfg.role, cfg.issuer, cfg.destination, 2u};
    CHECK(mm_journal_confirm(j, &rcpt) == MM_JOURNAL_OK);

    /* 2) Fail over to fallback flash and write seqs 3..4 (seg 3) and 5..6 (seg 5). */
    barrier_ctl bc = {.fail_remaining = 3};
    mm_journal_set_barrier(j, fail_barrier, &bc);
    memset(big, 3, sizeof big);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 300u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 300u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 300u, 1, big, sizeof big, &seq) == MM_JOURNAL_IO);
    for (uint64_t s = 3; s <= 6; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    /* 3) Trust & remount primary SD, reclaim confirmed seg 1, and write seqs 7..8 on primary (seg 7). */
    CHECK(mm_journal_trust_primary(j));
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, fake_free_space, &sd_space) == MM_MOUNT_JOURNAL);
    CHECK(mm_journal_reclaim(j) == MM_JOURNAL_OK);
    for (uint64_t s = 7; s <= 8; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_journal_close(j);

    /* 4) Simulate prior crash leaving header-only seg 3 AND seg 5 on primary SD
     *    (matching fallback's seg 3 [oldest_seqs] AND fallback's seg 5 [newest_seq]). */
    CHECK(write_empty_header_segment(sd_dir, key, strlen(key), 3u, 1u) == 0);
    CHECK(write_empty_header_segment(sd_dir, key, strlen(key), 5u, 1u) == 0);

    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && st.segment_count == 3u && st.oldest_seq == 3u);

    /* 5) Retire BOTH crash-left empty segments (3 and 5) on primary SD during rollover to seg 9:
     *    neither must advance pending_evict_last or synthesize MM_LOSS_EVICTED! */
    countdown_space cs = {.low_remaining = 2};
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, countdown_free_space, &cs) == MM_MOUNT_JOURNAL);
    memset(big, 9, sizeof big);
    CHECK(mm_journal_append(j, MM_KIND_DATA, 900u, 2, big, sizeof big, &seq) == MM_JOURNAL_OK);
    CHECK(seq == 9u);

    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.retired_segments == 2u && st.segment_count == 2u && st.oldest_seq == 7u);
    CHECK(st.high == 9u); /* No false MM_LOSS_EVICTED record emitted! */

    uint64_t dstart = 0;
    CHECK(mm_journal_delivery_start(j, 3u, &dstart) == MM_JOURNAL_OK && dstart == 3u);
    uint8_t buf[300];
    size_t len = 0;
    for (uint64_t s = 3; s <= 9; s++) {
        CHECK(mm_journal_read(j, s, buf, sizeof buf, &len) == MM_JOURNAL_OK);
        mm_record rec;
        size_t used = 0;
        CHECK(mm_record_decode(buf, len, &rec, &used) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s && ((const uint8_t *)rec.payload)[0] == (uint8_t)s);
    }

    mm_journal_close(j);
    return 0;
}

static int test_oldest_seq_populated_after_transient_scan_failure(void)
{
    char parent_dir[128], sd_dir[160], fl_dir[128];
    make_dir(parent_dir, "scanfail-p");
    make_dir(fl_dir, "scanfail-fl");
    snprintf(sd_dir, sizeof sd_dir, "%s/sd", parent_dir);

    const char *key = "walter\x1fradar\x1fld2450";
    mm_journal_config cfg = {
        .stream = {322, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = NULL, .segment_bytes = 512, .expected = true},
            {.dir = fl_dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 2,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* Mount primary while sd_dir does not exist yet so initial scan_medium_index fails
     * (leaving oldest_count == 0 and oldest_complete == false). */
    uint64_t cid = mm_card_id(0x03, 0x66666666u, 0x1A2);
    CHECK(mm_journal_mount_primary(j, sd_dir, cid, NULL, NULL) == MM_MOUNT_JOURNAL);

    /* Directory becomes available; append 3 records spanning 2 segments (seg 1 and seg 3). */
    CHECK(mkdir(sd_dir, 0700) == 0);
    uint8_t big[200];
    uint64_t seq = 0;
    for (uint64_t s = 1; s <= 3; s++) {
        memset(big, (uint8_t)s, sizeof big);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, big, sizeof big, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.active_medium == 0u && st.segment_count == 2u && st.oldest_seq == 1u && st.high == 3u);

    mm_multi_usage u;
    CHECK(mm_journal_multi_usage(j, 0, &u));
    CHECK(u.segment_count == 2u && u.oldest_seq == 1u && u.newest_seq == 3u);

    mm_journal_close(j);
    return 0;
}

typedef struct {
    uint64_t calls;
} yield_counter;

static void cleanup_test_dir(const char *dir)
{
    if (!dir || !dir[0]) return;
    DIR *d = opendir(dir);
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

static void count_yield_cb(void *ctx)
{
    yield_counter *yc = ctx;
    yc->calls++;
}

static int test_cold_seek_small_records_and_yield(void)
{
    char dir[128];
    make_dir(dir, "coldseek");

    const char *key = "device\x1fsensor\x1fsmall";
    mm_journal_config cfg = {
        .stream = {401u, 1u, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545u,
        .destination = 5460545u,
    };
    const uint32_t total_records = 11000u;
    const uint32_t plen = 7u;
    const uint64_t target = 10900u;

    yield_counter yc = {0};
    mm_multi_options opt = {
        .media = {
            {.dir = dir, .segment_bytes = 512u * 1024u, .expected = true},
        },
        .medium_count = 1u,
        .yield_fn = count_yield_cb,
        .yield_ctx = &yc,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    uint8_t payloads[500][7];
    mm_sample rows[500];
    for (uint32_t base = 0; base < total_records; base += 500u) {
        uint32_t n = (total_records - base < 500u) ? (total_records - base) : 500u;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t seq = (uint64_t)(base + i + 1u);
            for (size_t b = 0; b < plen; b++)
                payloads[i][b] = (uint8_t)((seq * 29u + b * 7u) & 0xFFu);
            rows[i] = (mm_sample){
                .kind = MM_KIND_DATA,
                .mono_us = seq * 1000u,
                .boot = 1u,
                .payload = payloads[i],
                .len = plen,
            };
        }
        uint64_t first = 0;
        CHECK(mm_journal_append_group(j, rows, n, &first) == MM_JOURNAL_OK);
        CHECK(first == (uint64_t)(base + 1u));
    }
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 1u && st.high == total_records);
    mm_journal_close(j);

    /* Reopen cold with yield callback and probe near the end of the segment. */
    yc.calls = 0u;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    /* Boot recovery scans the newest segment and must also yield. */
    CHECK(yc.calls >= total_records / MM_MULTI_YIELD_RECORDS - 1u);

    yc.calls = 0u;
    uint64_t found = 0;
    CHECK(mm_journal_delivery_start(j, target, &found) == MM_JOURNAL_OK && found == target);
    CHECK(yc.calls >= (target - 1u) / MM_MULTI_YIELD_RECORDS - 1u);

    /* Read target..total_records sequentially via mm_journal_reader. */
    mm_journal_reader r;
    mm_journal_reader_init(&r, j);
    uint8_t buf[64];
    for (uint64_t s = target; s <= total_records; s++) {
        size_t used = 0;
        CHECK(mm_journal_reader_read(&r, s, buf, sizeof buf, &used) == MM_JOURNAL_OK);
        mm_record dec;
        size_t consumed = 0;
        CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && consumed == used);
        CHECK(dec.seq == s && dec.len == plen);
        for (size_t b = 0; b < plen; b++)
            CHECK(((const uint8_t *)dec.payload)[b] == (uint8_t)((s * 29u + b * 7u) & 0xFFu));
    }
    mm_journal_reader_close(&r);
    mm_journal_close(j);

    /* Reopen cold: verify MM_JOURNAL_TOO_SMALL retry preserves rec_start on bulk seek. */
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    yc.calls = 0u;
    size_t need = 0;
    uint8_t tiny[8];
    CHECK(mm_journal_read(j, target + 25u, tiny, sizeof tiny, &need) == MM_JOURNAL_TOO_SMALL);
    CHECK(need == MM_RECORD_HEADER_SIZE + plen);
    CHECK(yc.calls >= (target + 24u) / MM_MULTI_YIELD_RECORDS - 1u);
    CHECK(mm_journal_read(j, target + 25u, buf, sizeof buf, &need) == MM_JOURNAL_OK);
    mm_record dec;
    size_t consumed = 0;
    CHECK(mm_record_decode(buf, need, &dec, &consumed) == MM_OK && dec.seq == target + 25u);
    mm_journal_close(j);

    /* Verify default NULL yield_fn works identically. */
    mm_multi_options no_yield = opt;
    no_yield.yield_fn = NULL;
    no_yield.yield_ctx = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &no_yield) == MM_JOURNAL_OK);
    CHECK(mm_journal_delivery_start(j, target, &found) == MM_JOURNAL_OK && found == target);
    CHECK(mm_journal_read(j, target, buf, sizeof buf, &need) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(buf, need, &dec, &consumed) == MM_OK && dec.seq == target);
    mm_journal_close(j);
    cleanup_test_dir(dir);
    return 0;
}

static int test_cold_seek_torn_tail_and_corrupt_mid_segment(void)
{
    char dir[128];
    make_dir(dir, "torncorrupt");

    const char *key = "device\x1fsensor\x1frecover";
    mm_journal_config cfg = {
        .stream = {402u, 1u, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545u,
        .destination = 5460545u,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = dir, .segment_bytes = 16u * 1024u, .expected = true},
        },
        .medium_count = 1u,
    };

    /* Write segment 1 (seqs 1..300) and segment 2 (seqs 400..410 via floor jump). */
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    uint8_t p[7] = {1, 2, 3, 4, 5, 6, 7};
    for (uint64_t s = 1; s <= 300; s++) {
        p[0] = (uint8_t)(s & 0xFFu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 10u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    CHECK(mm_journal_raise_floor(j, 400u) == MM_JOURNAL_OK);
    for (uint64_t s = 400; s <= 410; s++) {
        p[0] = (uint8_t)(s & 0xFFu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 10u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_journal_close(j);

    /* Case 1: Append a torn 12-byte partial record header at the end of segment 1. */
    char seg1_path[320];
    snprintf(seg1_path, sizeof seg1_path, "%s/%016llx.mms", dir, 1ULL);
    FILE *f = fopen(seg1_path, "ab");
    CHECK(f != NULL);
    uint8_t partial_hdr[12] = {'M', 'R', MM_WIRE_VERSION, MM_KIND_DATA, 7, 0, 0, 0, 0, 0, 0, 0};
    CHECK(fwrite(partial_hdr, 1u, sizeof partial_hdr, f) == sizeof partial_hdr);
    CHECK(fclose(f) == 0);

    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    uint8_t rbuf[128];
    size_t rlen = 0;
    CHECK(mm_journal_read(j, 300u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(j, 301u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_NOT_FOUND);
    uint64_t next_seq = 0;
    CHECK(mm_journal_next(j, 301u, &next_seq) == MM_JOURNAL_OK && next_seq == 400u);
    mm_journal_close(j);

    /* Case 2: Replace torn header with valid 32 B header (seq=301, plen=50) + only 10 B payload. */
    struct stat st;
    CHECK(stat(seg1_path, &st) == 0);
    CHECK(truncate(seg1_path, st.st_size - (off_t)sizeof partial_hdr) == 0);
    f = fopen(seg1_path, "ab");
    CHECK(f != NULL);
    uint8_t dummy50[50] = {0};
    uint8_t torn_rh[MM_RECORD_HEADER_SIZE];
    CHECK(mm_record_header(torn_rh, MM_KIND_DATA, 301u, 3010u, 1u, dummy50, sizeof dummy50) == MM_OK);
    CHECK(fwrite(torn_rh, 1u, sizeof torn_rh, f) == sizeof torn_rh);
    CHECK(fwrite(dummy50, 1u, 10u, f) == 10u);
    CHECK(fclose(f) == 0);

    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(j, 300u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(j, 301u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_read(j, 302u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_next(j, 302u, &next_seq) == MM_JOURNAL_OK && next_seq == 400u);
    mm_journal_close(j);

    /* Case 3: Corrupt record header magic in the middle of segment 1 (record 150). */
    size_t hdr_size = 28u + strlen(key);
    long rec150_off = (long)(hdr_size + 149u * (MM_RECORD_HEADER_SIZE + sizeof p));
    f = fopen(seg1_path, "r+b");
    CHECK(f != NULL);
    CHECK(fseek(f, rec150_off, SEEK_SET) == 0);
    uint8_t bad_magic[2] = {'X', 'X'};
    CHECK(fwrite(bad_magic, 1u, sizeof bad_magic, f) == sizeof bad_magic);
    CHECK(fclose(f) == 0);

    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(j, 149u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(j, 150u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_read(j, 200u, rbuf, sizeof rbuf, &rlen) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_next(j, 150u, &next_seq) == MM_JOURNAL_OK && next_seq == 400u);
    mm_journal_close(j);
    cleanup_test_dir(dir);
    return 0;
}

static int test_cold_seek_large_payload_and_probe_across_segments(void)
{
    char dir[128];
    make_dir(dir, "largeprobe");

    const char *key = "device\x1fsensor\x1flarge";
    mm_journal_config cfg = {
        .stream = {403u, 1u, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545u,
        .destination = 5460545u,
    };
    yield_counter yc = {0};
    mm_multi_options opt = {
        .media = {
            {.dir = dir, .segment_bytes = 512u * 1024u, .expected = true},
        },
        .medium_count = 1u,
        .yield_fn = count_yield_cb,
        .yield_ctx = &yc,
    };

    /* Write 20 large 20 KiB records (> 4 KiB scan buffer and > 16 KiB yield byte bound). */
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    const uint32_t big_len = 20000u;
    uint8_t *big = malloc(big_len);
    uint8_t *out = malloc(MM_RECORD_HEADER_SIZE + big_len);
    CHECK(big != NULL && out != NULL);
    for (uint64_t s = 1; s <= 20; s++) {
        memset(big, (int)(s + 0x20u), big_len);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 500u, 1u, big, big_len, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_journal_close(j);

    /* Reopen cold and seek to record 19: exercises large-payload fseek skip + byte yield. */
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    yc.calls = 0u;
    size_t got = 0;
    CHECK(mm_journal_read(j, 19u, out, MM_RECORD_HEADER_SIZE + big_len, &got) == MM_JOURNAL_OK);
    CHECK(got == MM_RECORD_HEADER_SIZE + big_len);
    CHECK(yc.calls >= 10u);
    mm_record dec;
    size_t consumed = 0;
    CHECK(mm_record_decode(out, got, &dec, &consumed) == MM_OK && dec.seq == 19u && dec.len == big_len);
    CHECK(((const uint8_t *)dec.payload)[0] == (uint8_t)(19u + 0x20u));
    CHECK(((const uint8_t *)dec.payload)[big_len - 1u] == (uint8_t)(19u + 0x20u));
    mm_journal_close(j);
    free(big);
    free(out);

    /* Probe across many segments (150 segments): probe_next must invoke yield_fn. */
    char seg_dir[128];
    make_dir(seg_dir, "manyseg");
    opt.media[0].dir = seg_dir;
    opt.media[0].segment_bytes = 512u;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    uint8_t rec300[300];
    for (uint64_t s = 1; s <= 150; s++) {
        memset(rec300, (int)(s & 0xFFu), sizeof rec300);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 10u, 1u, rec300, sizeof rec300, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_multi_stats st;
    CHECK(mm_journal_multi_stats(j, &st));
    CHECK(st.segment_count == 150u);
    mm_journal_close(j);

    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    yc.calls = 0u;
    uint64_t found = 0;
    CHECK(mm_journal_delivery_start(j, 120u, &found) == MM_JOURNAL_OK && found == 120u);
    CHECK(yc.calls >= 2u);

    /* mm_journal_multi_usage also walks all segment files and yields. */
    yc.calls = 0u;
    mm_multi_usage u;
    CHECK(mm_journal_multi_usage(j, 0u, &u) && u.segment_count == 150u);
    CHECK(yc.calls >= 2u);
    mm_journal_close(j);
    cleanup_test_dir(seg_dir);
    cleanup_test_dir(dir);
    return 0;
}

static int test_cold_reader_eof_then_append_same_reader(void)
{
    char dir[128];
    make_dir(dir, "eofappend");

    const char *key = "device\x1fsensor\x1f" "eof";
    mm_journal_config cfg = {
        .stream = {404u, 1u, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545u,
        .destination = 5460545u,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = dir, .segment_bytes = 64u * 1024u, .expected = true},
        },
        .medium_count = 1u,
    };

    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* Append 1..3, cold-read 3 on a reader (hits EOF in bulk read), then append 4
     * and read 4 on the same reader. */
    uint8_t p[16];
    for (uint64_t s = 1; s <= 3; s++) {
        memset(p, (int)(s + 0x10u), sizeof p);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }

    mm_journal_reader r;
    mm_journal_reader_init(&r, j);
    uint8_t buf[128];
    size_t used = 0;
    CHECK(mm_journal_reader_read(&r, 3u, buf, sizeof buf, &used) == MM_JOURNAL_OK);
    mm_record dec;
    size_t consumed = 0;
    CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && dec.seq == 3u && dec.len == sizeof p);
    CHECK(((const uint8_t *)dec.payload)[0] == 0x13u);

    memset(p, 0x14, sizeof p);
    uint64_t seq4 = 0;
    CHECK(mm_journal_append(j, MM_KIND_DATA, 400u, 1u, p, sizeof p, &seq4) == MM_JOURNAL_OK);
    CHECK(seq4 == 4u);

    CHECK(mm_journal_reader_read(&r, 4u, buf, sizeof buf, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && dec.seq == 4u && dec.len == sizeof p);
    CHECK(((const uint8_t *)dec.payload)[0] == 0x14u);

    mm_journal_reader_close(&r);
    mm_journal_close(j);
    cleanup_test_dir(dir);
    return 0;
}

static int test_cold_reader_too_small_and_straddle_next(void)
{
    char dir[128];
    make_dir(dir, "straddle");

    const char *key = "device\x1fsensor\x1fstrad";
    mm_journal_config cfg = {
        .stream = {405u, 1u, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545u,
        .destination = 5460545u,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = dir, .segment_bytes = 256u * 1024u, .expected = true},
        },
        .medium_count = 1u,
    };

    /* Header is 28 + 19 = 47 B. Each 400 B record (32 B header + 368 B payload) puts
     * record 11 at offset 47 + 10*400 = 4047 (avail = 49 B in 4096 B buf, so total > avail). */
    const uint32_t plen = 368u;
    const size_t rec_len = MM_RECORD_HEADER_SIZE + plen;
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    uint8_t payload[368];
    for (uint64_t s = 1; s <= 20; s++) {
        for (size_t i = 0; i < plen; i++)
            payload[i] = (uint8_t)((s * 31u + i * 3u) & 0xFFu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1u, payload, plen, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    mm_journal_close(j);

    /* (b) Cold mm_journal_reader_read hits MM_JOURNAL_TOO_SMALL, retries in place on same reader,
     *     then reads seq + 1 on the same reader. */
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    mm_journal_reader r;
    mm_journal_reader_init(&r, j);
    uint8_t tiny[32];
    uint8_t buf[512];
    size_t used = 0;
    CHECK(mm_journal_reader_read(&r, 15u, tiny, sizeof tiny, &used) == MM_JOURNAL_TOO_SMALL);
    CHECK(used == rec_len);
    CHECK(mm_journal_reader_read(&r, 15u, buf, sizeof buf, &used) == MM_JOURNAL_OK && used == rec_len);
    mm_record dec;
    size_t consumed = 0;
    CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && dec.seq == 15u && dec.len == plen);
    CHECK(((const uint8_t *)dec.payload)[0] == (uint8_t)((15u * 31u) & 0xFFu));
    CHECK(((const uint8_t *)dec.payload)[plen - 1u] == (uint8_t)((15u * 31u + (plen - 1u) * 3u) & 0xFFu));

    CHECK(mm_journal_reader_read(&r, 16u, buf, sizeof buf, &used) == MM_JOURNAL_OK && used == rec_len);
    CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && dec.seq == 16u && dec.len == plen);
    CHECK(((const uint8_t *)dec.payload)[0] == (uint8_t)((16u * 31u) & 0xFFu));
    mm_journal_reader_close(&r);
    mm_journal_close(j);

    /* (c) Cold mm_journal_reader_read matches record 11 (total > avail straddling 4 KiB buffer),
     *     then reads record 12 on the same reader. */
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);
    mm_journal_reader_init(&r, j);
    CHECK(mm_journal_reader_read(&r, 11u, buf, sizeof buf, &used) == MM_JOURNAL_OK && used == rec_len);
    CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && dec.seq == 11u && dec.len == plen);
    for (size_t i = 0; i < plen; i++)
        CHECK(((const uint8_t *)dec.payload)[i] == (uint8_t)((11u * 31u + i * 3u) & 0xFFu));

    CHECK(mm_journal_reader_read(&r, 12u, buf, sizeof buf, &used) == MM_JOURNAL_OK && used == rec_len);
    CHECK(mm_record_decode(buf, used, &dec, &consumed) == MM_OK && dec.seq == 12u && dec.len == plen);
    for (size_t i = 0; i < plen; i++)
        CHECK(((const uint8_t *)dec.payload)[i] == (uint8_t)((12u * 31u + i * 3u) & 0xFFu));

    mm_journal_reader_close(&r);
    mm_journal_close(j);
    cleanup_test_dir(dir);
    return 0;
}

static int test_non_monotonic_write_refused_and_segments_intact(void)
{
    char dir[128];
    make_dir(dir, "nonmono");

    const char *key = "sensor\x1f" "mono\x1f" "loc";
    mm_journal_config cfg = {
        .stream = {601, 1, key, strlen(key)},
        .mode = MM_JOURNAL_ORIGIN,
        .role = MM_DESTINATION,
        .issuer = 5460545,
        .destination = 5460545,
    };
    mm_multi_options opt = {
        .media = {
            {.dir = dir, .segment_bytes = 512, .expected = true},
        },
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *j = NULL;
    CHECK(mm_journal_open_multi(&j, &cfg, &opt) == MM_JOURNAL_OK);

    /* Append 4 records (200 B each) across two 512 B segments: 1..2 and 3..4. */
    uint8_t payload[200];
    uint64_t seq = 0;
    for (uint64_t s = 1u; s <= 4u; s++) {
        memset(payload, (uint8_t)(0x30u + s), sizeof payload);
        CHECK(mm_journal_append(j, MM_KIND_DATA, s * 100u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
        CHECK(seq == s);
    }
    CHECK(mm_journal_high(j) == 4u);

    mm_multi *m = mm_journal_multi_handle(j);
    CHECK(m != NULL);

    /* Attempt non-monotonic writes at seq == high (4), open segment start (3),
     * and closed segment start (1). Each must be refused with MM_JOURNAL_CONFLICT
     * and leave committed segments untouched. */
    const uint64_t bad_seqs[3] = {4u, 3u, 1u};
    for (size_t i = 0; i < 3u; i++) {
        uint8_t bad_frame[MM_RECORD_HEADER_SIZE + sizeof payload];
        memset(bad_frame + MM_RECORD_HEADER_SIZE, 0xEE, sizeof payload);
        CHECK(mm_record_header(bad_frame, MM_KIND_DATA, bad_seqs[i], 9999u, 1,
                               bad_frame + MM_RECORD_HEADER_SIZE, sizeof payload) == MM_OK);
        mm_journal_status st = mm_multi_append_encoded(m, bad_frame, sizeof bad_frame,
                                                       bad_seqs[i], bad_seqs[i], 1);
        CHECK(st == MM_JOURNAL_CONFLICT);
        CHECK(mm_journal_high(j) == 4u);
    }

    /* All 4 committed records must read back with their exact original payloads. */
    for (uint64_t s = 1u; s <= 4u; s++) {
        uint8_t wire[300];
        size_t used = 0;
        CHECK(mm_journal_read(j, s, wire, sizeof wire, &used) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == s && rec.len == sizeof payload);
        for (size_t b = 0; b < sizeof payload; b++)
            CHECK(((const uint8_t *)rec.payload)[b] == (uint8_t)(0x30u + s));
    }

    /* A subsequent monotonic write at seq 5 (> high) still succeeds. */
    uint8_t good_frame[MM_RECORD_HEADER_SIZE + sizeof payload];
    memset(good_frame + MM_RECORD_HEADER_SIZE, 0x35, sizeof payload);
    CHECK(mm_record_header(good_frame, MM_KIND_DATA, 5u, 500u, 1,
                           good_frame + MM_RECORD_HEADER_SIZE, sizeof payload) == MM_OK);
    CHECK(mm_multi_append_encoded(m, good_frame, sizeof good_frame, 5u, 5u, 1) == MM_JOURNAL_OK);
    CHECK(mm_journal_high(j) == 5u);

    uint8_t wire[300];
    size_t used = 0;
    mm_record rec;
    size_t consumed = 0;
    CHECK(mm_journal_read(j, 5u, wire, sizeof wire, &used) == MM_JOURNAL_OK);
    CHECK(mm_record_decode(wire, used, &rec, &consumed) == MM_OK && rec.seq == 5u);
    CHECK(((const uint8_t *)rec.payload)[0] == 0x35);

    mm_journal_close(j);
    cleanup_test_dir(dir);
    return 0;
}

int main(void)
{
    if (test_failover_cid_holdoff_and_multimedium_read()) return 1;
    if (test_skip_holdback_and_free_space_retire()) return 1;
    if (test_o1_stats_fields_and_open_failure_cleanup()) return 1;
    if (test_multi_usage_report()) return 1;
    if (test_retire_cross_medium_eviction_accuracy()) return 1;
    if (test_retire_cache_refill_over_16()) return 1;
    if (test_reclaim_updates_stats_and_cache()) return 1;
    if (test_reader_cross_segment_and_bounds()) return 1;
    if (test_reader_too_small_retry()) return 1;
    if (test_reader_cross_medium_failover_and_remount()) return 1;
    if (test_failed_new_segment_write_no_stray_or_drift()) return 1;
    if (test_retire_crash_left_duplicate_first_seq_no_false_eviction()) return 1;
    if (test_oldest_seq_populated_after_transient_scan_failure()) return 1;
    if (test_cold_seek_small_records_and_yield()) return 1;
    if (test_cold_seek_torn_tail_and_corrupt_mid_segment()) return 1;
    if (test_cold_seek_large_payload_and_probe_across_segments()) return 1;
    if (test_cold_reader_eof_then_append_same_reader()) return 1;
    if (test_cold_reader_too_small_and_straddle_next()) return 1;
    if (test_non_monotonic_write_refused_and_segments_intact()) return 1;
    return 0;
}
