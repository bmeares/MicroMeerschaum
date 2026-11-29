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

int main(void)
{
    if (test_failover_cid_holdoff_and_multimedium_read()) return 1;
    if (test_skip_holdback_and_free_space_retire()) return 1;
    return 0;
}
