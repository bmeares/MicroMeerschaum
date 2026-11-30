// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/peer.h"
#include "micromeerschaum/sender.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%d: %s\n", __LINE__, #c); exit(1); } } while (0)
static const char key[] = "sensor\x1ftemp\x1f";
static const mm_stream stream = {1, 8, key, sizeof(key)-1};

static void cleanup_dir(const char *path)
{
    DIR *dir = opendir(path);
    CHECK(dir != NULL);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        CHECK(unlinkat(dirfd(dir), entry->d_name, 0) == 0);
    }
    CHECK(closedir(dir) == 0 && rmdir(path) == 0);
}

static mm_journal *open_node(const char *path, mm_journal_mode mode, mm_receipt_role role,
                             uint64_t issuer, bool create)
{
    mm_journal *j;
    mm_journal_config config = {stream, mode, role, issuer, 9, 0};
    mm_volume_options opt = {4, 512, MM_KEEP_NEW};
    CHECK(mm_journal_open_volume(&j, path, &config, &opt, create) == MM_JOURNAL_OK);
    return j;
}

static mm_journal *open_custody_backend(const char *path, bool use_volume, bool create)
{
    mm_journal *j = NULL;
    mm_journal_config config = {stream, MM_JOURNAL_RECEIVER, MM_CUSTODY, 2, 9, 0};
    if (use_volume) {
        mm_volume_options opt = {8, 1024, MM_KEEP_OLD};
        CHECK(mm_journal_open_volume(&j, path, &config, &opt, create) == MM_JOURNAL_OK);
    } else {
        CHECK(mm_journal_open(&j, path, &config, create) == MM_JOURNAL_OK);
    }
    return j;
}

static size_t build_origin_batch(uint8_t *out, size_t cap, uint64_t first, uint64_t last)
{
    CHECK(first > 0 && last >= first);
    mm_v1_batch hdr = {
        .stream = stream,
        .destination = 9,
        .hop_count = 0,
        .count = (uint32_t)(last - first + 1u),
    };
    size_t off = mm_v1_batch_header(out, cap, &hdr);
    CHECK(off > 0);
    for (uint64_t seq = first; seq <= last; ++seq) {
        uint8_t payload[4];
        payload[0] = (uint8_t)(seq & 0xffu);
        payload[1] = (uint8_t)((seq >> 8) & 0xffu);
        payload[2] = (uint8_t)((seq >> 16) & 0xffu);
        payload[3] = (uint8_t)((seq >> 24) & 0xffu);
        CHECK(off + MM_RECORD_HEADER_SIZE + sizeof(payload) <= cap);
        CHECK(mm_record_header(out + off, MM_KIND_DATA, seq, seq * 10u, 1u,
                               payload, sizeof(payload)) == MM_OK);
        off += MM_RECORD_HEADER_SIZE;
        memcpy(out + off, payload, sizeof(payload));
        off += sizeof(payload);
    }
    return off;
}

typedef struct {
    uint64_t expected_first;
    uint64_t expected_last;
    uint64_t confirmed_through;
    unsigned batches;
} mock_dest_ctx;

static mm_journal_status mock_dest_exchange(void *ctx, const uint8_t *data, size_t len,
                                            uint8_t *reply, size_t cap, size_t *reply_len)
{
    mock_dest_ctx *d = ctx;
    mm_v1_batch b;
    size_t hlen = 0;
    uint64_t first = 0, last = 0;
    CHECK(mm_v1_batch_validate(data, len, &b, &hlen, &first, &last) == MM_OK);
    CHECK(mm_stream_equal(&b.stream, &stream));
    CHECK(b.destination == 9u);
    CHECK(b.hop_count == 1u && b.hops[0].node == 2u);
    CHECK(first == d->expected_first && last == d->expected_last);
    d->batches++;
    d->confirmed_through = last;
    mm_receipt rcpt = {
        .stream = stream,
        .role = MM_DESTINATION,
        .issuer = 9u,
        .destination = 9u,
        .through = last,
    };
    *reply_len = mm_receipt_encode(reply, cap, &rcpt);
    CHECK(*reply_len > 0);
    return MM_JOURNAL_OK;
}

static void test_seed_custody_midstream(bool use_volume)
{
    char dir[] = "/tmp/mm-custody-seed-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[128];
    snprintf(path, sizeof path, "%s/custody", dir);
    if (!use_volume) CHECK(mkdir(path, 0700) == 0);

    mm_journal *relay = open_custody_backend(path, use_volume, true);
    CHECK(mm_journal_seed_custody(relay, 340000u) == MM_JOURNAL_OK);
    CHECK(mm_journal_prefix(relay) == 340000u);
    CHECK(mm_journal_confirmed(relay) == 340000u);
    CHECK(mm_journal_high(relay) == 340000u);

    /* Ingest [340,001..340,005] via mm_peer_receive -> MM_CUSTODY(340,005). */
    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t batch_len = build_origin_batch(batch, sizeof batch, 340001u, 340005u);
    size_t reply_len = 0;
    CHECK(mm_peer_receive(relay, 1u, batch, batch_len, reply, sizeof reply, &reply_len) == MM_JOURNAL_OK);
    mm_receipt rcpt;
    CHECK(mm_receipt_decode(reply, reply_len, &rcpt) == MM_OK);
    CHECK(rcpt.role == MM_CUSTODY && rcpt.issuer == 2u && rcpt.through == 340005u);
    CHECK(mm_journal_prefix(relay) == 340005u);
    CHECK(mm_journal_high(relay) == 340005u);
    CHECK(mm_journal_confirmed(relay) == 340000u);

    /* Close and reopen: anchored floor and ingested records survive. */
    mm_journal_close(relay);
    relay = open_custody_backend(path, use_volume, false);
    CHECK(mm_journal_prefix(relay) == 340005u);
    CHECK(mm_journal_high(relay) == 340005u);
    CHECK(mm_journal_confirmed(relay) == 340000u);

    /* Forward via mm_peer_batch (sanity check) and mm_send_window -> confirm MM_DESTINATION(340,005). */
    uint8_t fwd[512];
    size_t fwd_len = 0;
    CHECK(mm_peer_batch(relay, 340000u, 5u, fwd, sizeof fwd, &fwd_len) == MM_JOURNAL_OK);
    mm_v1_batch fb;
    size_t fh = 0;
    uint64_t ff = 0, fl = 0;
    CHECK(mm_v1_batch_validate(fwd, fwd_len, &fb, &fh, &ff, &fl) == MM_OK);
    CHECK(ff == 340001u && fl == 340005u && fb.hop_count == 1u && fb.hops[0].node == 2u);

    mock_dest_ctx dest = {340001u, 340005u, 0u, 0u};
    mm_send_result sres;
    CHECK(mm_send_window(relay, 9u, mock_dest_exchange, &dest, fwd, sizeof fwd, 4u, &sres) == MM_JOURNAL_OK);
    CHECK(sres.batches == 1u && sres.through == 340005u && dest.batches == 1u);
    CHECK(mm_journal_confirmed(relay) == 340005u);

    /* Reclaim and verify records are gone even across reopen. */
    CHECK(mm_journal_reclaim(relay) == MM_JOURNAL_OK);
    uint8_t rec_buf[64];
    size_t used = 0;
    for (uint64_t seq = 340001u; seq <= 340005u; ++seq)
        CHECK(mm_journal_read(relay, seq, rec_buf, sizeof rec_buf, &used) == MM_JOURNAL_NOT_FOUND);

    mm_journal_close(relay);
    relay = open_custody_backend(path, use_volume, false);
    CHECK(mm_journal_prefix(relay) == 340005u);
    CHECK(mm_journal_confirmed(relay) == 340005u);
    CHECK(mm_journal_high(relay) == 340005u);
    CHECK(mm_journal_read(relay, 340005u, rec_buf, sizeof rec_buf, &used) == MM_JOURNAL_NOT_FOUND);
    mm_journal_close(relay);

    if (use_volume) CHECK(unlink(path) == 0);
    else cleanup_dir(path);
    CHECK(rmdir(dir) == 0);
}

static int failing_barrier(int fd, void *ctx)
{
    (void)fd;
    (void)ctx;
    return -1;
}

typedef struct {
    bool fail_next;
} test_alloc_ctx;

static void *test_alloc_fn(void *ctx, size_t size)
{
    test_alloc_ctx *a = ctx;
    if (a->fail_next) return NULL;
    return malloc(size);
}

static void *test_realloc_fn(void *ctx, void *ptr, size_t size)
{
    test_alloc_ctx *a = ctx;
    if (a->fail_next) return NULL;
    return realloc(ptr, size);
}

static void test_free_fn(void *ctx, void *ptr)
{
    (void)ctx;
    free(ptr);
}

static void test_seed_custody_guards_and_reseed(void)
{
    char dir[] = "/tmp/mm-custody-guard-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char orig_path[128], dest_path[128], cust_path[128], nomem_path[128], multi_dir[128];
    snprintf(orig_path, sizeof orig_path, "%s/orig.mmv", dir);
    snprintf(dest_path, sizeof dest_path, "%s/dest.mmv", dir);
    snprintf(cust_path, sizeof cust_path, "%s/cust.mmv", dir);
    snprintf(nomem_path, sizeof nomem_path, "%s/nomem.mmv", dir);
    snprintf(multi_dir, sizeof multi_dir, "%s/multi", dir);
    CHECK(mkdir(multi_dir, 0700) == 0);

    /* NULL handle and non-custody roles/modes are rejected with INVALID. */
    CHECK(mm_journal_seed_custody(NULL, 100u) == MM_JOURNAL_INVALID);

    mm_journal *orig = open_node(orig_path, MM_JOURNAL_ORIGIN, MM_CUSTODY, 2u, true);
    CHECK(mm_journal_seed_custody(orig, 100u) == MM_JOURNAL_INVALID);
    mm_journal_close(orig);

    mm_journal *dest = open_node(dest_path, MM_JOURNAL_RECEIVER, MM_DESTINATION, 9u, true);
    CHECK(mm_journal_seed_custody(dest, 100u) == MM_JOURNAL_INVALID);
    mm_journal_close(dest);

    mm_journal_config mcfg = {stream, MM_JOURNAL_ORIGIN, MM_DESTINATION, 9u, 9u, 0};
    mm_multi_options mopt = {.media = {{.dir = multi_dir, .segment_bytes = 4096}}, .medium_count = 1};
    mm_journal *multi = NULL;
    CHECK(mm_journal_open_multi(&multi, &mcfg, &mopt) == MM_JOURNAL_OK);
    CHECK(mm_journal_seed_custody(multi, 100u) == MM_JOURNAL_INVALID);
    mm_journal_close(multi);

    /* Idempotency on fresh and seeded custody journal, conflict when confirmed < high,
     * and re-seeding after drain. */
    mm_journal *relay = open_custody_backend(cust_path, true, true);
    CHECK(mm_journal_seed_custody(relay, 0u) == MM_JOURNAL_OK);
    CHECK(mm_journal_prefix(relay) == 0u && mm_journal_confirmed(relay) == 0u && mm_journal_high(relay) == 0u);

    CHECK(mm_journal_seed_custody(relay, 340000u) == MM_JOURNAL_OK);
    CHECK(mm_journal_seed_custody(relay, 0u) == MM_JOURNAL_OK);
    CHECK(mm_journal_seed_custody(relay, 100000u) == MM_JOURNAL_OK);
    CHECK(mm_journal_seed_custody(relay, 340000u) == MM_JOURNAL_OK);
    CHECK(mm_journal_prefix(relay) == 340000u && mm_journal_confirmed(relay) == 340000u &&
          mm_journal_high(relay) == 340000u);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = build_origin_batch(batch, sizeof batch, 340001u, 340005u);
    size_t rlen = 0;
    CHECK(mm_peer_receive(relay, 1u, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(relay) == 340000u && mm_journal_high(relay) == 340005u);

    /* Unconfirmed held records -> CONFLICT (never skip unconfirmed records). */
    CHECK(mm_journal_seed_custody(relay, 350000u) == MM_JOURNAL_CONFLICT);
    CHECK(mm_journal_seed_custody(relay, 340000u) == MM_JOURNAL_CONFLICT);
    CHECK(mm_journal_seed_custody(relay, 0u) == MM_JOURNAL_CONFLICT);
    CHECK(mm_journal_confirmed(relay) == 340000u && mm_journal_high(relay) == 340005u &&
          mm_journal_prefix(relay) == 340005u);

    /* Confirm and reclaim -> idle drained (confirmed == high == 340,005), re-seed to 350,000. */
    mm_receipt dest_rcpt = {stream, MM_DESTINATION, 9u, 9u, 340005u};
    CHECK(mm_journal_confirm(relay, &dest_rcpt) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(relay) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(relay) == 340005u && mm_journal_high(relay) == 340005u);

    CHECK(mm_journal_seed_custody(relay, 350000u) == MM_JOURNAL_OK);
    CHECK(mm_journal_prefix(relay) == 350000u && mm_journal_confirmed(relay) == 350000u &&
          mm_journal_high(relay) == 350000u);

    mm_journal_close(relay);
    relay = open_custody_backend(cust_path, true, false);
    CHECK(mm_journal_prefix(relay) == 350000u && mm_journal_confirmed(relay) == 350000u &&
          mm_journal_high(relay) == 350000u);

    blen = build_origin_batch(batch, sizeof batch, 350001u, 350003u);
    CHECK(mm_peer_receive(relay, 1u, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    mm_receipt decoded;
    CHECK(mm_receipt_decode(reply, rlen, &decoded) == MM_OK && decoded.through == 350003u);
    CHECK(mm_journal_prefix(relay) == 350003u);

    /* Drain [350,001..350,003], then verify failing barrier marks journal UNCERTAIN. */
    dest_rcpt.through = 350003u;
    CHECK(mm_journal_confirm(relay, &dest_rcpt) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(relay) == MM_JOURNAL_OK);
    mm_journal_set_barrier(relay, failing_barrier, NULL);
    CHECK(mm_journal_seed_custody(relay, 360000u) == MM_JOURNAL_UNCERTAIN);
    CHECK(mm_journal_needs_reopen(relay));
    CHECK(mm_journal_seed_custody(relay, 360000u) == MM_JOURNAL_UNCERTAIN);
    mm_journal_close(relay);

    /* Allocation failure before store_state leaves disk state untouched. */
    test_alloc_ctx actx = {false};
    mm_allocator alloc = {test_alloc_fn, test_realloc_fn, test_free_fn, &actx};
    mm_journal_config ccfg = {stream, MM_JOURNAL_RECEIVER, MM_CUSTODY, 2u, 9u, 0};
    mm_volume_options vopt = {8, 1024, MM_KEEP_OLD};
    mm_journal *nomem = NULL;
    CHECK(mm_journal_open_volume_alloc(&nomem, nomem_path, &ccfg, &vopt, &alloc, true) == MM_JOURNAL_OK);
    actx.fail_next = true;
    CHECK(mm_journal_seed_custody(nomem, 340000u) == MM_JOURNAL_NOMEM);
    CHECK(!mm_journal_needs_reopen(nomem));
    actx.fail_next = false;
    mm_journal_close(nomem);

    nomem = open_custody_backend(nomem_path, true, false);
    CHECK(mm_journal_confirmed(nomem) == 0u && mm_journal_prefix(nomem) == 0u &&
          mm_journal_high(nomem) == 0u);
    mm_journal_close(nomem);

    CHECK(unlink(orig_path) == 0 && unlink(dest_path) == 0 &&
          unlink(cust_path) == 0 && unlink(nomem_path) == 0);
    cleanup_dir(multi_dir);
    CHECK(rmdir(dir) == 0);
}

static void test_seed_custody_out_of_order(bool use_volume)
{
    char dir[] = "/tmp/mm-custody-ooo-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[128];
    snprintf(path, sizeof path, "%s/custody", dir);
    if (!use_volume) CHECK(mkdir(path, 0700) == 0);

    mm_journal *relay = open_custody_backend(path, use_volume, true);
    CHECK(mm_journal_seed_custody(relay, 340000u) == MM_JOURNAL_OK);

    /* Out-of-order [340,004..340,005] arrives before [340,001..340,003]:
     * prefix must remain anchored at 340,000 until the gap closes. */
    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = build_origin_batch(batch, sizeof batch, 340004u, 340005u);
    size_t rlen = 0;
    CHECK(mm_peer_receive(relay, 1u, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    mm_receipt rcpt;
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK);
    CHECK(rcpt.role == MM_CUSTODY && rcpt.through == 340000u);
    CHECK(mm_journal_prefix(relay) == 340000u);
    CHECK(mm_journal_high(relay) == 340005u);
    CHECK(mm_journal_confirmed(relay) == 340000u);

    /* Destination confirm above the gap is clamped to prefix 340,000. */
    mm_receipt dest_rcpt = {stream, MM_DESTINATION, 9u, 9u, 340005u};
    CHECK(mm_journal_confirm(relay, &dest_rcpt) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(relay) == 340000u);

    /* Reopen preserves the held gap state. */
    mm_journal_close(relay);
    relay = open_custody_backend(path, use_volume, false);
    CHECK(mm_journal_prefix(relay) == 340000u);
    CHECK(mm_journal_high(relay) == 340005u);
    CHECK(mm_journal_confirmed(relay) == 340000u);

    /* Gap closes with [340,001..340,003] -> prefix jumps to 340,005. */
    blen = build_origin_batch(batch, sizeof batch, 340001u, 340003u);
    CHECK(mm_peer_receive(relay, 1u, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK);
    CHECK(rcpt.role == MM_CUSTODY && rcpt.through == 340005u);
    CHECK(mm_journal_prefix(relay) == 340005u);
    CHECK(mm_journal_high(relay) == 340005u);

    mm_journal_close(relay);
    relay = open_custody_backend(path, use_volume, false);
    CHECK(mm_journal_prefix(relay) == 340005u && mm_journal_high(relay) == 340005u);
    mm_journal_close(relay);

    if (use_volume) CHECK(unlink(path) == 0);
    else cleanup_dir(path);
    CHECK(rmdir(dir) == 0);
}

static size_t send(mm_journal *from, mm_journal *to, uint64_t sender, uint64_t after,
                   uint32_t count, uint8_t reply[MM_RECEIPT_MAX], uint64_t prefix)
{
    uint8_t batch[512];
    size_t n, reply_len;
    CHECK(mm_peer_batch(from, after, count, batch, sizeof batch, &n) == MM_JOURNAL_OK);
    CHECK(mm_peer_receive(to, sender, batch, n, reply, MM_RECEIPT_MAX, &reply_len) == MM_JOURNAL_OK);
    mm_receipt decoded;
    CHECK(mm_receipt_decode(reply, reply_len, &decoded) == MM_OK && decoded.through == prefix);
    return reply_len;
}

int main(void)
{
    char dir[] = "/tmp/mm-custody-XXXXXX";
    CHECK(mkdtemp(dir));
    char a[80], b[80], d[80];
    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    snprintf(d, sizeof d, "%s/d", dir);
    mm_journal *origin = open_node(a, MM_JOURNAL_ORIGIN, MM_CUSTODY, 2, true);
    mm_journal *relay = open_node(b, MM_JOURNAL_RECEIVER, MM_CUSTODY, 2, true);
    mm_journal *dest = open_node(d, MM_JOURNAL_RECEIVER, MM_DESTINATION, 9, true);
    uint8_t original[33], result[33], reply[MM_RECEIPT_MAX], stale[MM_RECEIPT_MAX];
    uint64_t seq;
    size_t n;
    for (uint8_t i = 1; i <= 3; ++i)
        CHECK(mm_journal_append(origin, MM_KIND_DATA, i, 3, &i, 1, &seq) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(origin, 3, original, sizeof original, &n) == MM_JOURNAL_OK);
    send(origin, relay, 1, 0, 1, reply, 1); /* Lost custody reply. */
    mm_journal_close(relay);
    relay = open_node(b, MM_JOURNAL_RECEIVER, MM_CUSTODY, 2, false);
    CHECK(mm_journal_confirmed(origin) == 0);
    size_t stale_len = send(origin, relay, 1, 0, 1, stale, 1);
    send(origin, relay, 1, 2, 1, reply, 1);
    n = send(origin, relay, 1, 1, 1, reply, 3);
    CHECK(mm_peer_confirm(origin, 2, reply, n) == MM_JOURNAL_OK);
    CHECK(mm_peer_confirm(origin, 2, stale, stale_len) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(origin) == 3 && mm_journal_confirmed(relay) == 0);
    CHECK(mm_journal_reclaim(origin) == MM_JOURNAL_OK);
    /* Save a replay for after release, and a direct route to the final node. */
    uint8_t retry[512], direct[512];
    size_t retry_len, direct_len;
    CHECK(mm_peer_batch(relay, 0, 3, retry, sizeof retry, &retry_len) == MM_JOURNAL_OK);
    mm_v1_batch found;
    size_t h;
    uint64_t first, last;
    CHECK(mm_v1_batch_validate(retry, retry_len, &found, &h, &first, &last) == MM_OK);
    found.hop_count = 0; /* Same originals arrive via another authenticated link. */
    direct_len = mm_v1_batch_header(direct, sizeof direct, &found);
    memcpy(direct + direct_len, retry + h, retry_len - h);
    direct_len += retry_len - h;
    mm_journal_close(origin);
    CHECK(unlink(a) == 0); /* The destination has never met the origin. */
    mm_journal_close(relay);
    relay = open_node(b, MM_JOURNAL_RECEIVER, MM_CUSTODY, 2, false);
    CHECK(mm_peer_confirm(relay, 2, reply, n) != MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(relay) == MM_JOURNAL_OK);
    send(relay, dest, 2, 0, 3, reply, 3); /* Lost destination reply. */
    CHECK(mm_journal_read(relay, 3, result, sizeof result, &n) == MM_JOURNAL_OK);
    mm_journal_close(dest);
    dest = open_node(d, MM_JOURNAL_RECEIVER, MM_DESTINATION, 9, false);
    n = send(relay, dest, 2, 0, 3, reply, 3);
    CHECK(mm_peer_confirm(relay, 9, reply, n) == MM_JOURNAL_OK);
    CHECK(mm_journal_reclaim(relay) == MM_JOURNAL_OK);
    mm_journal_close(relay);
    relay = open_node(b, MM_JOURNAL_RECEIVER, MM_CUSTODY, 2, false);
    CHECK(mm_journal_prefix(relay) == 3 && mm_journal_confirmed(relay) == 3);
    CHECK(mm_journal_read(relay, 3, result, sizeof result, &n) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_journal_read(dest, 3, result, sizeof result, &n) == MM_JOURNAL_OK);
    CHECK(n == sizeof original && !memcmp(result, original, n));
    CHECK(mm_peer_receive(relay, 1, direct, direct_len, reply, sizeof reply, &n) == MM_JOURNAL_OK);
    CHECK(mm_journal_read(relay, 3, result, sizeof result, &n) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_peer_receive(dest, 1, direct, direct_len, reply, sizeof reply, &n) == MM_JOURNAL_OK);
    mm_journal_close(dest);
    dest = open_node(d, MM_JOURNAL_RECEIVER, MM_DESTINATION, 9, false);
    CHECK(mm_journal_route_count(dest) == 2);
    for (size_t i = 0; i < 2; ++i) {
        mm_route_range r;
        CHECK(mm_journal_route_get(dest, i, &r) == MM_JOURNAL_OK);
        CHECK(r.first == 1 && r.last == 3);
        CHECK(i ? (r.sender == 1 && !r.hop_count) :
                  (r.sender == 2 && r.hop_count == 1 && r.hops[0].node == 2));
    }
    mm_journal_close(relay);
    mm_journal_close(dest);
    CHECK(unlink(b) == 0 && unlink(d) == 0 && rmdir(dir) == 0);
    test_seed_custody_midstream(true);
    test_seed_custody_midstream(false);
    test_seed_custody_guards_and_reseed();
    test_seed_custody_out_of_order(true);
    test_seed_custody_out_of_order(false);
}
