// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/custody.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/relay.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; \
} } while (0)

/* Deterministic keyed hash stub for host protocol/auth testing (distinct per
 * key, message, label and nonce). Production ESP-IDF uses mbedTLS HMAC-SHA256. */
static void test_hmac(const uint8_t *key, size_t key_len,
                      const uint8_t *msg, size_t msg_len,
                      uint8_t out[MM_RELAY_MAC_BYTES], void *ctx)
{
    (void)ctx;
    uint32_t base = mm_crc32(0u, key, key_len);
    base = mm_crc32(base, msg, msg_len);
    for (size_t i = 0; i < MM_RELAY_MAC_BYTES; i++) {
        uint8_t idx = (uint8_t)i;
        uint32_t h = mm_crc32(base, &idx, 1u);
        out[i] = (uint8_t)(h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24));
    }
}

static uint8_t nonce_seed = 1u;
static void test_random(uint8_t *out, size_t len, void *ctx)
{
    (void)ctx;
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)(nonce_seed++ * 37u + i);
}

static int64_t fake_clock(void *ctx)
{
    return *(const int64_t *)ctx;
}

typedef struct {
    mm_journal *dest;
    uint64_t sender;
    size_t max_batch_seen;
} dest_ctx;

static mm_journal_status dest_exchange(void *ctx, const uint8_t *data, size_t len,
                                       uint8_t *reply, size_t cap, size_t *reply_len)
{
    dest_ctx *d = ctx;
    if (len > d->max_batch_seen) d->max_batch_seen = len;
    return mm_peer_receive(d->dest, d->sender, data, len, reply, cap, reply_len);
}

/* Pump messages between orphan and relay through SDU fragmentation/reassembly
 * at arbitrary MTU (e.g. 2048 B L2CAP CoC or 244 B GATT). */
static void run_loopback(mm_relay_orphan *orphan, mm_relay_client *relay, size_t sdu_mtu)
{
    static uint8_t buf_a[65536], buf_b[65536], asm_buf_a[65536], asm_buf_b[65536], sdu[2048];
    mm_relay_assembler asm_r, asm_o;
    mm_relay_assembler_init(&asm_r, asm_buf_a, sizeof asm_buf_a);
    mm_relay_assembler_init(&asm_o, asm_buf_b, sizeof asm_buf_b);

    mm_relay_frame out_o = {.data = buf_a, .cap = sizeof buf_a};
    mm_relay_action act = mm_relay_orphan_hello(orphan, &out_o);
    bool to_relay = true;

    for (int step = 0; step < 200; step++) {
        if (act == MM_RELAY_ACT_CLOSE || act == MM_RELAY_ACT_NONE) break;
        mm_relay_frame *src = to_relay ? &out_o : &out_o;
        mm_relay_assembler *dst_asm = to_relay ? &asm_r : &asm_o;
        size_t n_sdus = mm_relay_sdu_count(src->len, sdu_mtu);
        mm_relay_asm_result res = MM_RELAY_ASM_PARTIAL;
        for (size_t i = 0; i < n_sdus; i++) {
            size_t sn = mm_relay_sdu_encode(src->type, src->data, src->len, i, sdu_mtu, sdu);
            res = mm_relay_assembler_feed(dst_asm, sdu, sn);
        }
        if (res != MM_RELAY_ASM_MESSAGE) break;
        bool closing = (act == MM_RELAY_ACT_SEND_CLOSE);
        mm_relay_frame next = {.data = to_relay ? buf_b : buf_a, .cap = sizeof buf_a};
        if (to_relay) {
            act = mm_relay_client_handle(relay, dst_asm->type, dst_asm->buf, dst_asm->len, &next);
        } else {
            act = mm_relay_orphan_handle(orphan, dst_asm->type, dst_asm->buf, dst_asm->len, &next);
        }
        out_o = next;
        to_relay = !to_relay;
        if (closing && act == MM_RELAY_ACT_CLOSE) break;
    }
}

static int test_durable_custody_reboot_and_drain(void)
{
    char org_dir[128] = "/tmp/mm-rel-org-XXXXXX";
    char cust_dir[128] = "/tmp/mm-rel-cust-XXXXXX";
    char dest_dir[128] = "/tmp/mm-rel-dest-XXXXXX";
    CHECK(mkdtemp(org_dir) && mkdtemp(cust_dir) && mkdtemp(dest_dir));

    const char *key = "walter\x1fradar\x1fld2450";
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const uint8_t psk[] = "site-secret-mesh-key-2026";

    /* Orphan uses multi-medium journal configured for direct MM_DESTINATION uploads. */
    mm_journal_config ocfg = {{ORPHAN, 7, key, strlen(key)}, MM_JOURNAL_ORIGIN, MM_DESTINATION, DEST, DEST, 0};
    mm_multi_options mopt = {
        .media = {{.dir = org_dir, .segment_bytes = 65536}},
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *orphan_j = NULL;
    CHECK(mm_journal_open_multi(&orphan_j, &ocfg, &mopt) == MM_JOURNAL_OK);

    /* Record 25 radar frames on orphan. */
    for (int i = 1; i <= 25; i++) {
        uint8_t p[39];
        memset(p, (uint8_t)i, sizeof p);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, (uint64_t)i * 1000u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
    }

    /* Wrong PSK key is rejected cleanly. */
    mm_relay_orphan orphan_bad;
    mm_relay_orphan_config o_rcfg = {
        .journal = orphan_j,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 1024,
        .allow_custody = true, .allow_destination = true,
    };
    CHECK(mm_relay_orphan_init(&orphan_bad, &o_rcfg));

    int64_t utc = 1732900000000000LL;
    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 8,
        .volume = {.segments = 16, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .clock_fn = fake_clock, .clock_ctx = &utc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    const uint8_t wrong_psk[] = "wrong-key";
    mm_relay_client bad_client;
    mm_relay_client_config r_cfg = {
        .relay_id = RELAY, .expected_origin = ORPHAN, .expected_dest = DEST,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = wrong_psk, .key_len = sizeof wrong_psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 1024, .max_rounds = 20,
        .accept = mm_custody_receive, .accept_ctx = store,
    };
    CHECK(mm_relay_client_init(&bad_client, &r_cfg));
    run_loopback(&orphan_bad, &bad_client, 2048);
    CHECK(!bad_client.complete && !orphan_bad.authed && mm_journal_confirmed(orphan_j) == 0u);

    /* Correct PSK key drains orphan over L2CAP MTU 2048 into relay's durable custody store! */
    r_cfg.key = psk;
    r_cfg.key_len = sizeof psk - 1u;
    mm_relay_orphan orphan_ok;
    mm_relay_client relay_ok;
    CHECK(mm_relay_orphan_init(&orphan_ok, &o_rcfg));
    CHECK(mm_relay_client_init(&relay_ok, &r_cfg));
    run_loopback(&orphan_ok, &relay_ok, 2048);
    CHECK(relay_ok.complete && orphan_ok.drained && !relay_ok.used_volatile);
    CHECK(mm_journal_confirmed(orphan_j) == 25u);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 25u);

    /* Simulate relay reboot: close and reopen custody store -> records survive! */
    mm_custody_close(store);
    store = NULL;
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 25u);

    /* Relay forwards custody backlog upstream to destination in <= 56 KiB LTE batches. */
    mm_journal_config dcfg = {{ORPHAN, 7, key, strlen(key)}, MM_JOURNAL_RECEIVER, MM_DESTINATION, DEST, DEST, 0};
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);
    dest_ctx dc = {dest, RELAY, 0};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, dest_exchange, &dc, lte_buf, sizeof lte_buf, 20, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 25u);
    CHECK(mm_journal_prefix(dest) == 25u && mm_custody_pending_records(store) == 0u);
    CHECK(dc.max_batch_seen <= sizeof lte_buf);

    /* Verify route audit on destination recorded RELAY hop with real UTC timestamp! */
    CHECK(mm_journal_route_count(dest) >= 1u);
    mm_route_range rr;
    CHECK(mm_journal_route_get(dest, 0u, &rr) == MM_JOURNAL_OK);
    CHECK(rr.sender == RELAY && rr.hop_count == 1u &&
          rr.hops[0].node == RELAY && rr.hops[0].received_us == utc &&
          rr.hops[0].transport == MM_TRANSPORT_BLE);

    /* Test custody-full fallback to volatile pass-through over GATT-sized 244 B MTU! */
    for (int i = 26; i <= 30; i++) {
        uint8_t p[39];
        memset(p, (uint8_t)i, sizeof p);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, (uint64_t)i * 1000u, 1, p, sizeof p, &seq) == MM_JOURNAL_OK);
    }
    /* Create a 0-capacity-left custody store (max_streams=1 already full with another stream) or
     * simulate FULL accept callback + fallback_volatile=true. */
    r_cfg.accept = NULL; /* force volatile path or FULL fallback */
    r_cfg.volatile_exchange = dest_exchange;
    r_cfg.volatile_ctx = &dc;
    r_cfg.fallback_volatile = true;
    r_cfg.clock_fn = fake_clock;
    r_cfg.clock_ctx = &utc;
    CHECK(mm_relay_orphan_init(&orphan_ok, &o_rcfg));
    CHECK(mm_relay_client_init(&relay_ok, &r_cfg));
    run_loopback(&orphan_ok, &relay_ok, 244); /* GATT-sized MTU fallback */
    CHECK(relay_ok.complete && relay_ok.used_volatile && mm_journal_confirmed(orphan_j) == 30u);
    CHECK(mm_journal_prefix(dest) == 30u);

    mm_journal_close(dest);
    mm_custody_close(store);
    mm_journal_close(orphan_j);
    return 0;
}

static int cleanup_dir(const char *path)
{
    DIR *dir = opendir(path);
    CHECK(dir != NULL);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        CHECK(unlinkat(dirfd(dir), ent->d_name, 0) == 0);
    }
    CHECK(closedir(dir) == 0);
    CHECK(rmdir(path) == 0);
    return 0;
}

static uint64_t read_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; i++) v |= ((uint64_t)p[i]) << (i * 8u);
    return v;
}

static int auth_orphan_session(mm_relay_orphan *orphan, mm_journal *journal,
                               uint64_t relay_id, uint64_t origin, uint64_t dest)
{
    const uint8_t psk[] = "site-secret-mesh-key-2026";
    mm_relay_orphan_config o_cfg = {
        .journal = journal,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 1024,
        .allow_custody = true, .allow_destination = true,
    };
    mm_relay_client_config c_cfg = {
        .relay_id = relay_id, .expected_origin = origin, .expected_dest = dest,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .volatile_exchange = dest_exchange,
    };
    mm_relay_client client;
    CHECK(mm_relay_orphan_init(orphan, &o_cfg));
    CHECK(mm_relay_client_init(&client, &c_cfg));

    uint8_t hello_buf[256], auth_buf[256], welcome_buf[256];
    mm_relay_frame hello = {.data = hello_buf, .cap = sizeof hello_buf};
    mm_relay_frame auth = {.data = auth_buf, .cap = sizeof auth_buf};
    mm_relay_frame welcome = {.data = welcome_buf, .cap = sizeof welcome_buf};

    CHECK(mm_relay_orphan_hello(orphan, &hello) == MM_RELAY_ACT_SEND);
    CHECK(hello.type == MM_RELAY_HELLO);
    CHECK(mm_relay_client_handle(&client, hello.type, hello.data, hello.len, &auth) == MM_RELAY_ACT_SEND);
    CHECK(auth.type == MM_RELAY_AUTH);
    CHECK(mm_relay_orphan_handle(orphan, auth.type, auth.data, auth.len, &welcome) == MM_RELAY_ACT_SEND);
    CHECK(welcome.type == MM_RELAY_WELCOME);
    CHECK(orphan->authed && orphan->relay_id == relay_id);
    return 0;
}

static int check_receipt_int64_max_guard_role(mm_receipt_role role)
{
    char org_dir[128] = "/tmp/mm-28-rel-guard-XXXXXX";
    CHECK(mkdtemp(org_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const uint64_t issuer = (role == MM_CUSTODY) ? RELAY : DEST;
    const uint64_t limit  = (uint64_t)INT64_MAX;

    mm_journal_config ocfg = {{ORPHAN, 7, key, strlen(key)}, MM_JOURNAL_ORIGIN, MM_DESTINATION, DEST, DEST, 0};
    mm_multi_options mopt = {
        .media = {{.dir = org_dir, .segment_bytes = 65536}},
        .medium_count = 1,
        .initial_floor = limit,
    };
    mm_journal *orphan_j = NULL;
    CHECK(mm_journal_open_multi(&orphan_j, &ocfg, &mopt) == MM_JOURNAL_OK);

    /* Append at INT64_MAX and INT64_MAX + 1 so high > INT64_MAX; this ensures
     * rejecting INT64_MAX + 1 is enforced by the INT64_MAX guard rather than
     * the journal's through > high check. */
    uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint64_t seq = 0;
    CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, 1000u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
    CHECK(seq == limit);
    CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, 2000u, 1, payload, sizeof payload, &seq) == MM_JOURNAL_OK);
    CHECK(seq == limit + 1u);
    CHECK(mm_journal_high(orphan_j) == limit + 1u);
    CHECK(mm_journal_confirmed(orphan_j) == 0u);

    const uint64_t rejected_values[2] = {limit + 1u, UINT64_MAX};
    for (size_t i = 0; i < 2u; i++) {
        mm_relay_orphan orphan;
        CHECK(auth_orphan_session(&orphan, orphan_j, RELAY, ORPHAN, DEST) == 0);

        mm_receipt rcpt = {
            .stream = ocfg.stream,
            .role = role,
            .issuer = issuer,
            .destination = DEST,
            .through = rejected_values[i],
        };
        uint8_t rbuf[MM_RECEIPT_MAX];
        size_t rlen = mm_receipt_encode(rbuf, sizeof rbuf, &rcpt);
        CHECK(rlen > 0u);

        uint8_t out_buf[64];
        mm_relay_frame out = {.data = out_buf, .cap = sizeof out_buf};
        mm_relay_action act = mm_relay_orphan_handle(&orphan, MM_RELAY_RECEIPT, rbuf, rlen, &out);
        CHECK(act == MM_RELAY_ACT_SEND_CLOSE);
        CHECK(out.type == MM_RELAY_ERROR);
        CHECK(out.len == 1u);
        CHECK(out.data[0] == MM_RELAY_ERR_REJECTED);
        CHECK(mm_journal_confirmed(orphan_j) == 0u);
    }

    /* Boundary check: through == INT64_MAX is NOT rejected by the guard. */
    mm_relay_orphan orphan_ok;
    CHECK(auth_orphan_session(&orphan_ok, orphan_j, RELAY, ORPHAN, DEST) == 0);
    mm_receipt ok_rcpt = {
        .stream = ocfg.stream,
        .role = role,
        .issuer = issuer,
        .destination = DEST,
        .through = limit,
    };
    uint8_t ok_rbuf[MM_RECEIPT_MAX];
    size_t ok_rlen = mm_receipt_encode(ok_rbuf, sizeof ok_rbuf, &ok_rcpt);
    CHECK(ok_rlen > 0u);

    uint8_t ok_out_buf[64];
    mm_relay_frame ok_out = {.data = ok_out_buf, .cap = sizeof ok_out_buf};
    mm_relay_action ok_act = mm_relay_orphan_handle(&orphan_ok, MM_RELAY_RECEIPT, ok_rbuf, ok_rlen, &ok_out);
    CHECK(ok_act == MM_RELAY_ACT_SEND);
    CHECK(ok_out.type == MM_RELAY_CONFIRMED);
    CHECK(ok_out.len == 8u);
    CHECK(read_le64(ok_out.data) == limit);
    CHECK(mm_journal_confirmed(orphan_j) == limit);

    mm_journal_close(orphan_j);
    CHECK(cleanup_dir(org_dir) == 0);
    return 0;
}

static int test_receipt_int64_max_guard(void)
{
    CHECK(check_receipt_int64_max_guard_role(MM_CUSTODY) == 0);
    CHECK(check_receipt_int64_max_guard_role(MM_DESTINATION) == 0);
    return 0;
}

typedef struct {
    uint64_t floor, boot, sd_bad, acked;
    bool has_floor, has_boot, has_sd_bad, has_acked;
} relay_mem_meta;

static bool relay_meta_get(void *ctx, const char *key, uint64_t *out)
{
    const relay_mem_meta *m = ctx;
    if (!strcmp(key, "floor") && m->has_floor) { *out = m->floor; return true; }
    if (!strcmp(key, "boot") && m->has_boot) { *out = m->boot; return true; }
    if (!strcmp(key, "sd_bad") && m->has_sd_bad) { *out = m->sd_bad; return true; }
    if (!strcmp(key, "acked") && m->has_acked) { *out = m->acked; return true; }
    return false;
}

static bool relay_meta_set(void *ctx, const char *key, uint64_t value)
{
    relay_mem_meta *m = ctx;
    if (!strcmp(key, "floor")) { m->floor = value; m->has_floor = true; return true; }
    if (!strcmp(key, "boot")) { m->boot = value; m->has_boot = true; return true; }
    if (!strcmp(key, "sd_bad")) { m->sd_bad = value; m->has_sd_bad = true; return true; }
    if (!strcmp(key, "acked")) { m->acked = value; m->has_acked = true; return true; }
    return false;
}

static bool relay_meta_erase(void *ctx, const char *key)
{
    relay_mem_meta *m = ctx;
    bool had = false;
    if (!strcmp(key, "floor")) { had = m->has_floor; m->has_floor = false; m->floor = 0; }
    else if (!strcmp(key, "boot")) { had = m->has_boot; m->has_boot = false; m->boot = 0; }
    else if (!strcmp(key, "sd_bad")) { had = m->has_sd_bad; m->has_sd_bad = false; m->sd_bad = 0; }
    else if (!strcmp(key, "acked")) { had = m->has_acked; m->has_acked = false; m->acked = 0; }
    return had;
}

/* Advance a real MM_DESTINATION receiver journal's prefix to `through` by
 * ingesting a single MM_LOSS_EVICTED record covering [prev_prefix+1 .. through-1]
 * at sequence `through`. */
static int seed_dest_through(mm_journal *dest, uint64_t through)
{
    uint64_t prev = mm_journal_prefix(dest);
    CHECK(through > prev + 1u);
    uint8_t rec[MM_RECORD_HEADER_SIZE + MM_LOSS_SIZE];
    mm_loss loss = {.kind = MM_LOSS_EVICTED, .first = prev + 1u, .last = through - 1u};
    CHECK(mm_loss_encode(rec + MM_RECORD_HEADER_SIZE, &loss, through) == MM_OK);
    CHECK(mm_record_header(rec, MM_KIND_LOSS, through, through * 10u, 1u,
                           rec + MM_RECORD_HEADER_SIZE, MM_LOSS_SIZE) == MM_OK);
    CHECK(mm_journal_ingest(dest, rec, sizeof rec) == MM_JOURNAL_OK);
    CHECK(mm_journal_prefix(dest) == through);
    return 0;
}

static int test_midstream_custody_anchor_reboot_and_drain(void)
{
    char org_dir[128] = "/tmp/mm-28-mid-org-XXXXXX";
    char cust_dir[128] = "/tmp/mm-28-mid-cust-XXXXXX";
    char dest_dir[128] = "/tmp/mm-28-mid-dest-XXXXXX";
    CHECK(mkdtemp(org_dir) && mkdtemp(cust_dir) && mkdtemp(dest_dir));

    const char *key = "walter\x1fradar\x1fld2450";
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const uint8_t psk[] = "site-secret-mesh-key-2026";

    relay_mem_meta mstate = {
        .floor = 340001u, .has_floor = true,
        .acked = 340000u, .has_acked = true,
    };
    mm_meta_store meta = {relay_meta_get, relay_meta_set, relay_meta_erase, &mstate};
    mm_journal_config ocfg = {{ORPHAN, 7, key, strlen(key)}, MM_JOURNAL_ORIGIN, MM_DESTINATION, DEST, DEST, 0};
    mm_multi_options mopt = {
        .media = {{.dir = org_dir, .segment_bytes = 65536}},
        .medium_count = 1,
        .meta = &meta,
        .emit_gap_loss = true,
    };
    mm_journal *orphan_j = NULL;
    CHECK(mm_journal_open_multi(&orphan_j, &ocfg, &mopt) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(orphan_j) == 340000u);

    for (uint64_t i = 0; i < 5u; i++) {
        uint8_t p[16];
        memset(p, (int)(0x40u + i), sizeof p);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, (340001u + i) * 1000u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == 340001u + i);
    }

    int64_t utc = 1732900000000000LL;
    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 4,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .clock_fn = fake_clock, .clock_ctx = &utc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    mm_relay_orphan_config o_rcfg = {
        .journal = orphan_j,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 1024,
        .allow_custody = true, .allow_destination = true,
    };
    mm_relay_client_config r_cfg = {
        .relay_id = RELAY, .expected_origin = ORPHAN, .expected_dest = DEST,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 1024, .max_rounds = 20,
        .accept = mm_custody_receive, .accept_ctx = store,
    };

    mm_relay_orphan orphan;
    mm_relay_client relay;
    CHECK(mm_relay_orphan_init(&orphan, &o_rcfg));
    CHECK(mm_relay_client_init(&relay, &r_cfg));
    run_loopback(&orphan, &relay, 2048);

    CHECK(relay.complete && orphan.drained && !relay.used_volatile);
    CHECK(mm_journal_confirmed(orphan_j) == 340005u);
    CHECK(mm_custody_stream_count(store) == 1u);
    CHECK(mm_custody_pending_records(store) == 5u);

    /* Close and reopen custody store: pending records survive reboot. */
    mm_custody_close(store);
    store = NULL;
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u);
    CHECK(mm_custody_pending_records(store) == 5u);

    /* Drain custody store to destination seeded at 340,000. */
    mm_journal_config dcfg = {{ORPHAN, 7, key, strlen(key)}, MM_JOURNAL_RECEIVER, MM_DESTINATION, DEST, DEST, 0};
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);
    CHECK(seed_dest_through(dest, 340000u) == 0);

    dest_ctx dc = {dest, RELAY, 0};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, dest_exchange, &dc, lte_buf, sizeof lte_buf, 20, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 5u);
    CHECK(mm_journal_prefix(dest) == 340005u);
    CHECK(mm_custody_pending_records(store) == 0u);

    /* Same orphan uploads 340,006..350,000 directly elsewhere, then jumps to
     * acked = 350,000, floor = 350,001 with records 350,001..350,003 and drains
     * into the SAME already-drained custody slot without stalling. */
    mm_journal_close(orphan_j);
    orphan_j = NULL;
    mstate.acked = 350000u;
    mstate.has_acked = true;
    mstate.floor = 350001u;
    mstate.has_floor = true;
    CHECK(mm_journal_open_multi(&orphan_j, &ocfg, &mopt) == MM_JOURNAL_OK);
    CHECK(mm_journal_confirmed(orphan_j) == 350000u);

    for (uint64_t i = 0; i < 3u; i++) {
        uint8_t p[16];
        memset(p, (int)(0x60u + i), sizeof p);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, (350001u + i) * 1000u, 2u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == 350001u + i);
    }

    o_rcfg.journal = orphan_j;
    r_cfg.accept_ctx = store;
    CHECK(mm_relay_orphan_init(&orphan, &o_rcfg));
    CHECK(mm_relay_client_init(&relay, &r_cfg));
    run_loopback(&orphan, &relay, 2048);

    CHECK(relay.complete && orphan.drained && !relay.used_volatile);
    CHECK(mm_journal_confirmed(orphan_j) == 350003u);
    CHECK(mm_custody_stream_count(store) == 1u);
    CHECK(mm_custody_pending_records(store) == 3u);

    /* Destination already received 340,006..350,000 directly; drain 350,001..350,003. */
    CHECK(seed_dest_through(dest, 350000u) == 0);
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, dest_exchange, &dc, lte_buf, sizeof lte_buf, 20, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 3u);
    CHECK(mm_journal_prefix(dest) == 350003u);
    CHECK(mm_custody_pending_records(store) == 0u);

    mm_journal_close(dest);
    mm_custody_close(store);
    mm_journal_close(orphan_j);
    CHECK(cleanup_dir(org_dir) == 0);
    CHECK(cleanup_dir(cust_dir) == 0);
    CHECK(cleanup_dir(dest_dir) == 0);
    return 0;
}

static size_t build_test_batch(uint8_t *out, size_t cap, const mm_stream *stream,
                               uint64_t dest, uint64_t first, uint64_t last,
                               size_t hop_count, const mm_hop *hops)
{
    mm_v1_batch hdr = {
        .stream = *stream,
        .destination = dest,
        .hop_count = hop_count,
        .count = (first > 0u && last >= first) ? (uint32_t)(last - first + 1u) : 0u,
    };
    if (hop_count > 0u && hops) memcpy(hdr.hops, hops, hop_count * sizeof(mm_hop));
    size_t off = mm_v1_batch_header(out, cap, &hdr);
    if (!off) return 0u;
    if (hdr.count == 0u) return off;
    for (uint64_t seq = first; seq <= last; seq++) {
        uint8_t payload[8];
        for (unsigned j = 0; j < 8u; j++) payload[j] = (uint8_t)((seq >> (j * 8u)) & 0xffu);
        if (off + MM_RECORD_HEADER_SIZE + sizeof payload > cap) return 0u;
        if (mm_record_header(out + off, MM_KIND_DATA, seq, seq * 10u, 1u,
                             payload, sizeof payload) != MM_OK)
            return 0u;
        off += MM_RECORD_HEADER_SIZE;
        memcpy(out + off, payload, sizeof payload);
        off += sizeof payload;
    }
    return off;
}

static int test_midstream_out_of_order_gap_in_active_window(void)
{
    char cust_dir[128] = "/tmp/mm-28-ooo-cust-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const mm_stream stream = {ORPHAN, 7u, key, strlen(key)};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 2,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;
    mm_receipt rcpt;

    /* Empty receipt-query batch must NOT seed custody. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 0u, 0u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK);
    CHECK(rcpt.role == MM_CUSTODY && rcpt.through == 0u);
    CHECK(mm_custody_pending_records(store) == 0u);

    /* Ingest [340,001..340,002] -> anchors base at 340,000, receipt advances to 340,002. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 340001u, 340002u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK);
    CHECK(rcpt.role == MM_CUSTODY && rcpt.through == 340002u);
    CHECK(mm_custody_pending_records(store) == 2u);

    /* Unbridged gap [340,005..340,006] above non-drained [340,001..340,002] MUST be
     * refused with MM_JOURNAL_FULL (reply_len == 0, slot unmodified) so mm_relay_client
     * can carry it via volatile pass-through without wedging the custody slot. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 340005u, 340006u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_FULL);
    CHECK(rlen == 0u);
    CHECK(mm_custody_pending_records(store) == 2u);

    /* Contiguous [340,003..340,004] succeeds and advances the custody receipt to 340,004. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 340003u, 340004u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK);
    CHECK(rcpt.role == MM_CUSTODY && rcpt.through == 340004u);
    CHECK(mm_custody_pending_records(store) == 4u);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

static int test_custody_receive_prevalidation(void)
{
    char cust_dir[128] = "/tmp/mm-28-preval-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const mm_stream stream = {ORPHAN, 7u, key, key_len};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 2,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t rlen = 0;

    /* 1. Mismatched authenticated_origin (hop_count == 0) -> INVALID, no slot created. */
    size_t blen = build_test_batch(batch, sizeof batch, &stream, DEST, 1u, 2u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN + 1u, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 0u);

    /* 2. Mismatched authenticated_origin (hop_count == 1) -> must match last hop, not origin. */
    mm_hop one_hop[1] = {{.node = 0x9999ULL, .received_us = 1000, .transport = MM_TRANSPORT_BLE}};
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 1u, 2u, 1u, one_hop);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 0u);

    /* 3. hop_count == MM_BATCH_MAX_HOPS -> INVALID, no slot created. */
    mm_hop max_hops[MM_BATCH_MAX_HOPS];
    for (size_t i = 0; i < MM_BATCH_MAX_HOPS; i++) {
        max_hops[i] = (mm_hop){.node = 0x100u + (uint64_t)i, .received_us = 1000, .transport = MM_TRANSPORT_BLE};
    }
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 1u, 2u, MM_BATCH_MAX_HOPS, max_hops);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, max_hops[MM_BATCH_MAX_HOPS - 1u].node, batch, blen,
                             reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 0u);

    /* 4. Too-small reply_cap -> TOO_SMALL, no slot created. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 1u, 2u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply,
                             MM_RECEIPT_FIXED_SIZE + key_len - 1u, &rlen) == MM_JOURNAL_TOO_SMALL);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 0u);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

typedef struct {
    uint64_t dest_id;
    uint64_t deny_origin; /* If non-zero, fail exchange for this origin with MM_JOURNAL_IO. */
    size_t batches;
} multi_dest_ctx;

static mm_journal_status multi_dest_exchange(void *ctx, const uint8_t *data, size_t len,
                                             uint8_t *reply, size_t cap, size_t *reply_len)
{
    multi_dest_ctx *d = ctx;
    mm_v1_batch b;
    size_t hlen = 0;
    uint64_t first = 0, last = 0;
    if (mm_v1_batch_validate(data, len, &b, &hlen, &first, &last) != MM_OK)
        return MM_JOURNAL_INVALID;
    if (d->deny_origin && b.stream.origin == d->deny_origin)
        return MM_JOURNAL_IO;
    d->batches++;
    mm_receipt rcpt = {
        .stream = b.stream,
        .role = MM_DESTINATION,
        .issuer = d->dest_id,
        .destination = d->dest_id,
        .through = last,
    };
    *reply_len = mm_receipt_encode(reply, cap, &rcpt);
    return *reply_len ? MM_JOURNAL_OK : MM_JOURNAL_TOO_SMALL;
}

static void format_slot_mmv(char out[256], const char *root, const mm_stream *st)
{
    uint32_t crc = mm_crc32(0u, st->key, st->key_len);
    snprintf(out, 256u, "%s/c_%016" PRIx64 "_%016" PRIx64 "_%08" PRIx32 ".mmv",
             root, st->origin, st->generation, crc);
}

static int test_custody_lru_eviction_and_full_protection(void)
{
    char cust_dir[128] = "/tmp/mm-28-evict-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x1001ULL;
    const uint64_t ORIG_B = 0x1002ULL;
    const uint64_t ORIG_C = 0x1003ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};
    const mm_stream st_c = {ORIG_C, 1u, key, key_len};

    char path_a[256], path_b[256], path_c[256];
    format_slot_mmv(path_a, cust_dir, &st_a);
    format_slot_mmv(path_b, cust_dir, &st_b);
    format_slot_mmv(path_c, cust_dir, &st_c);

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 2,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;

    /* Fill both slots with active (unconfirmed) records from A and B. */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 6u);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) == 0);

    /* Both slots hold unconfirmed records -> C MUST fail with MM_JOURNAL_FULL (no eviction). */
    blen = build_test_batch(batch, sizeof batch, &st_c, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_C, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_FULL);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 6u);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) == 0 && access(path_c, F_OK) != 0);

    /* Drain both A and B to pending == 0. */
    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 2u && dres.records_confirmed == 6u);
    CHECK(mm_custody_pending_records(store) == 0u && mm_custody_stream_count(store) == 2u);

    /* Touch B via an empty receipt query so A is strictly the LRU drained slot. */
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 0u, 0u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);

    /* Pre-validation failures for C MUST NOT evict drained slot A. */
    blen = build_test_batch(batch, sizeof batch, &st_c, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_C + 99u, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) == 0 && mm_custody_stream_count(store) == 2u);
    CHECK(mm_custody_receive(store, ORIG_C, batch, blen, reply,
                             MM_RECEIPT_FIXED_SIZE + key_len - 1u, &rlen) == MM_JOURNAL_TOO_SMALL);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) == 0 && mm_custody_stream_count(store) == 2u);

    /* Plant a crash-leftover .mmv file at C's path to confirm clean replacement. */
    FILE *leftover = fopen(path_c, "wb");
    CHECK(leftover != NULL);
    CHECK(fwrite("stale", 1u, 5u, leftover) == 5u);
    CHECK(fclose(leftover) == 0);

    /* Valid receive from C evicts LRU drained slot A, unlinks A's .mmv, and ingests C. */
    CHECK(mm_custody_receive(store, ORIG_C, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    mm_receipt rcpt;
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 3u);
    CHECK(access(path_a, F_OK) != 0);
    CHECK(access(path_b, F_OK) == 0 && access(path_c, F_OK) == 0);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 3u);

    /* Close and reopen custody store: B (drained) and C (3 pending) reload cleanly. */
    mm_custody_close(store);
    store = NULL;
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 3u);

    /* Receiving from A again while C is active and B is drained evicts B (not active C). */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 10u, 11u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 11u);
    CHECK(access(path_b, F_OK) != 0);
    CHECK(access(path_a, F_OK) == 0 && access(path_c, F_OK) == 0);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 5u);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

typedef struct {
    size_t allocs;
    size_t frees;
    size_t live;
    bool fail_armed;
    size_t succeed_remaining;
} counting_alloc_ctx;

static void *counting_alloc_fn(void *ctx, size_t size)
{
    counting_alloc_ctx *c = ctx;
    if (c->fail_armed) {
        if (c->succeed_remaining == 0u) return NULL;
        c->succeed_remaining--;
    }
    void *p = malloc(size);
    if (p) {
        c->allocs++;
        c->live++;
    }
    return p;
}

static void *counting_realloc_fn(void *ctx, void *ptr, size_t size)
{
    counting_alloc_ctx *c = ctx;
    if (!ptr) return counting_alloc_fn(ctx, size);
    if (size == 0u) {
        free(ptr);
        c->frees++;
        c->live--;
        return NULL;
    }
    if (c->fail_armed) {
        if (c->succeed_remaining == 0u) return NULL;
        c->succeed_remaining--;
    }
    return realloc(ptr, size);
}

static void counting_free_fn(void *ctx, void *ptr)
{
    counting_alloc_ctx *c = ctx;
    if (!ptr) return;
    free(ptr);
    c->frees++;
    c->live--;
}

static int test_custody_prune_drained_and_allocator(void)
{
    char cust_dir[128] = "/tmp/mm-28-prune-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x2001ULL;
    const uint64_t ORIG_B = 0x2002ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};

    char path_a[256], path_b[256];
    format_slot_mmv(path_a, cust_dir, &st_a);
    format_slot_mmv(path_b, cust_dir, &st_b);

    counting_alloc_ctx actx = {0};
    mm_allocator alloc = {counting_alloc_fn, counting_realloc_fn, counting_free_fn, &actx};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 4,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .allocator = &alloc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(actx.allocs > 0u && actx.live > 0u);

    /* NULL and empty store prune -> 0. */
    CHECK(mm_custody_prune_drained(NULL) == 0u);
    CHECK(mm_custody_prune_drained(store) == 0u);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;

    /* Ingest active records for A (3) and B (4). */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 4u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 7u);
    CHECK(mm_custody_prune_drained(store) == 0u);

    /* Drain ONLY A (deny B so B stays active/unconfirmed). */
    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = ORIG_B, .batches = 0u};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_IO);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 3u);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 4u);

    /* Prune removes drained slot A, unlinks A's .mmv, and preserves active slot B. */
    size_t live_before_prune = actx.live;
    CHECK(mm_custody_prune_drained(store) == 1u);
    CHECK(actx.live < live_before_prune);
    CHECK(access(path_a, F_OK) != 0);
    CHECK(access(path_b, F_OK) == 0);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 4u);
    CHECK(mm_custody_prune_drained(store) == 0u);

    /* Reopen custody store: active slot B remains intact and drains cleanly. */
    mm_custody_close(store);
    store = NULL;
    CHECK(actx.live == 0u);

    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 4u);

    md.deny_origin = 0u;
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 4u);
    CHECK(mm_custody_pending_records(store) == 0u);

    CHECK(mm_custody_prune_drained(store) == 1u);
    CHECK(access(path_b, F_OK) != 0);
    CHECK(mm_custody_stream_count(store) == 0u);

    mm_custody_close(store);
    CHECK(actx.live == 0u && actx.allocs == actx.frees);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

static int test_custody_uncertain_slot_not_evicted_or_pruned(void)
{
    char cust_dir[128] = "/tmp/mm-28-uncertain-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x3001ULL;
    const uint64_t ORIG_B = 0x3002ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};

    char path_a[256];
    format_slot_mmv(path_a, cust_dir, &st_a);

    counting_alloc_ctx actx = {0};
    mm_allocator alloc = {counting_alloc_fn, counting_realloc_fn, counting_free_fn, &actx};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 1,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .allocator = &alloc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;

    /* Create slot A with an empty query (confirmed == 0, high == 0, segments unallocated). */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 0u, 0u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(access(path_a, F_OK) == 0);

    /* Allow route staging allocation (1), then fail remember()'s segment index growth
     * after mm_volume_publish() has already committed [1..3] on disk -> UNCERTAIN
     * while in-memory confirmed == 0 and high == 0. */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(blen > 0u);
    actx.fail_armed = true;
    actx.succeed_remaining = 1u;
    mm_journal_status st = mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen);
    actx.fail_armed = false;
    CHECK(st == MM_JOURNAL_UNCERTAIN);

    /* Uncertain slot MUST NOT be pruned even though in-memory confirmed == high == 0. */
    CHECK(mm_custody_prune_drained(store) == 0u);
    CHECK(mm_custody_stream_count(store) == 1u);
    CHECK(access(path_a, F_OK) == 0);

    /* Uncertain slot MUST NOT be evicted when max_streams is reached by another origin. */
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 2u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_FULL);
    CHECK(mm_custody_stream_count(store) == 1u);
    CHECK(access(path_a, F_OK) == 0);

    /* Reopen custody store: published records [1..3] survive and drain cleanly. */
    mm_custody_close(store);
    store = NULL;
    CHECK(actx.live == 0u);

    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u);
    CHECK(mm_custody_pending_records(store) == 3u);

    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 3u);
    CHECK(mm_custody_pending_records(store) == 0u);

    mm_custody_close(store);
    CHECK(actx.live == 0u && actx.allocs == actx.frees);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

static size_t build_single_record_batch(uint8_t *out, size_t cap, const mm_stream *stream,
                                        uint64_t dest, mm_kind kind, uint64_t seq,
                                        const uint8_t *payload, uint32_t payload_len)
{
    mm_v1_batch hdr = {
        .stream = *stream,
        .destination = dest,
        .hop_count = 0u,
        .count = 1u,
    };
    size_t off = mm_v1_batch_header(out, cap, &hdr);
    if (!off || off + MM_RECORD_HEADER_SIZE + payload_len > cap) return 0u;
    if (mm_record_header(out + off, kind, seq, seq * 10u, 1u, payload, payload_len) != MM_OK)
        return 0u;
    off += MM_RECORD_HEADER_SIZE;
    if (payload_len) memcpy(out + off, payload, payload_len);
    off += payload_len;
    return off;
}

static int test_custody_prevalidate_oversized_and_bad_loss(void)
{
    char cust_dir[128] = "/tmp/mm-28-preval2-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x4001ULL;
    const uint64_t ORIG_B = 0x4002ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};

    char path_a[256], path_b[256];
    format_slot_mmv(path_a, cust_dir, &st_a);
    format_slot_mmv(path_b, cust_dir, &st_b);

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 1,
        .volume = {.segments = 8, .segment_bytes = 512, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[1024], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;
    mm_receipt rcpt;

    /* 480 B payload + 32 B record header = 512 B > 512 - (28 + key_len). */
    uint8_t big_payload[480];
    memset(big_payload, 0xAB, sizeof big_payload);
    /* Malformed MM_KIND_LOSS payload: wrong length (4 B != MM_LOSS_SIZE) and invalid fields. */
    uint8_t bad_loss_payload[MM_LOSS_SIZE];
    memset(bad_loss_payload, 0, sizeof bad_loss_payload);
    bad_loss_payload[0] = (uint8_t)MM_LOSS_EVICTED;
    /* first = 0 (invalid) and last = 0 (invalid for evicted). */

    /* 1. On empty store: oversized & malformed loss batches MUST NOT create a slot. */
    blen = build_single_record_batch(batch, sizeof batch, &st_a, DEST, MM_KIND_DATA,
                                     100u, big_payload, (uint32_t)sizeof big_payload);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_TOO_SMALL);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 0u && access(path_a, F_OK) != 0);

    blen = build_single_record_batch(batch, sizeof batch, &st_a, DEST, MM_KIND_LOSS,
                                     100u, bad_loss_payload, (uint32_t)sizeof bad_loss_payload);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 0u && access(path_a, F_OK) != 0);

    /* Populate slot A with [1..3] and drain so slot A is idle/drained at confirmed == high == 3. */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 3u);

    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.records_confirmed == 3u && mm_custody_pending_records(store) == 0u);

    /* 2. Oversized & malformed loss batches for ORIG_B MUST NOT evict drained slot A. */
    blen = build_single_record_batch(batch, sizeof batch, &st_b, DEST, MM_KIND_DATA,
                                     1u, big_payload, (uint32_t)sizeof big_payload);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_TOO_SMALL);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 1u);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) != 0);

    blen = build_single_record_batch(batch, sizeof batch, &st_b, DEST, MM_KIND_LOSS,
                                     1u, bad_loss_payload, (uint32_t)sizeof bad_loss_payload);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 1u);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) != 0);

    /* 3. Oversized batch at seq 100 on idle drained slot A MUST NOT advance anchored floor to 99. */
    blen = build_single_record_batch(batch, sizeof batch, &st_a, DEST, MM_KIND_DATA,
                                     100u, big_payload, (uint32_t)sizeof big_payload);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_TOO_SMALL);
    CHECK(rlen == 0u && mm_custody_pending_records(store) == 0u);

    /* Subsequent earlier-sequence batch [4..5] (<= 99) MUST still be ingested, not skipped! */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 4u, 5u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 5u);
    CHECK(mm_custody_pending_records(store) == 2u);

    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.records_confirmed == 2u && mm_custody_pending_records(store) == 0u);

    /* 4. Malformed MM_KIND_LOSS batch at seq 200 on idle drained slot A MUST NOT advance floor to 199. */
    blen = build_single_record_batch(batch, sizeof batch, &st_a, DEST, MM_KIND_LOSS,
                                     200u, bad_loss_payload, (uint32_t)sizeof bad_loss_payload);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_INVALID);
    CHECK(rlen == 0u && mm_custody_pending_records(store) == 0u);

    /* Subsequent earlier-sequence batch [6..7] (<= 199) MUST still be ingested, not skipped! */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 6u, 7u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 7u);
    CHECK(mm_custody_pending_records(store) == 2u);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

static int test_custody_path_crc_collision_rejected(void)
{
    char cust_dir[128] = "/tmp/mm-28-crccol-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    /* Two distinct valid keys sharing identical IEEE CRC32 (0x70d6b298). */
    const char *k1 = "c\x1f" "m\x1f" "aaaa";
    const char *k2 = "c\x1f" "m\x1f" "b81_tRCY";
    CHECK(strcmp(k1, k2) != 0);
    CHECK(mm_crc32(0u, k1, strlen(k1)) == mm_crc32(0u, k2, strlen(k2)));

    const uint64_t ORIG  = 0x5001ULL;
    const uint64_t RELAY = 0x206ef1e29770ULL;
    const uint64_t DEST  = 5460545ULL;

    const mm_stream st1 = {ORIG, 1u, k1, strlen(k1)};
    const mm_stream st2 = {ORIG, 1u, k2, strlen(k2)};

    char path1[256];
    format_slot_mmv(path1, cust_dir, &st1);

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 2,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;

    /* Ingest active records [1..3] for st1. */
    blen = build_test_batch(batch, sizeof batch, &st1, DEST, 1u, 3u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 3u);
    CHECK(access(path1, F_OK) == 0);

    /* Incoming st2 shares (origin, generation, key_crc) -> MUST return CONFLICT
     * without unlinking st1's active .mmv file. */
    blen = build_test_batch(batch, sizeof batch, &st2, DEST, 1u, 2u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_CONFLICT);
    CHECK(rlen == 0u && mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 3u);
    CHECK(access(path1, F_OK) == 0);

    /* Reopen and drain st1 to prove its .mmv was not unlinked or overwritten. */
    mm_custody_close(store);
    store = NULL;
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 3u);

    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 3u);
    CHECK(mm_custody_pending_records(store) == 0u);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

typedef struct {
    mm_journal *dest;
    uint64_t sender;
    size_t max_ok_batches;
    size_t batches_seen;
    bool deliver_then_drop_reply;
} capped_dest_ctx;

static mm_journal_status capped_dest_exchange(void *ctx, const uint8_t *data, size_t len,
                                              uint8_t *reply, size_t cap, size_t *reply_len)
{
    capped_dest_ctx *c = ctx;
    if (c->batches_seen >= c->max_ok_batches) {
        if (c->deliver_then_drop_reply) {
            uint8_t tmp[MM_RECEIPT_MAX];
            size_t tmp_len = 0;
            (void)mm_peer_receive(c->dest, c->sender, data, len, tmp, sizeof tmp, &tmp_len);
        }
        return MM_JOURNAL_IO;
    }
    mm_journal_status st = mm_peer_receive(c->dest, c->sender, data, len, reply, cap, reply_len);
    if (st == MM_JOURNAL_OK) c->batches_seen++;
    return st;
}

static size_t build_loss_bridged_batch(uint8_t *out, size_t cap, const mm_stream *stream,
                                       uint64_t dest, uint64_t loss_seq, mm_loss_kind loss_kind,
                                       uint64_t loss_first, uint64_t loss_last,
                                       uint64_t data_last)
{
    mm_v1_batch hdr = {
        .stream = *stream,
        .destination = dest,
        .hop_count = 0u,
        .count = (uint32_t)(data_last - loss_seq + 1u),
    };
    size_t off = mm_v1_batch_header(out, cap, &hdr);
    if (!off) return 0u;

    uint8_t lpayload[MM_LOSS_SIZE];
    mm_loss loss = {.kind = loss_kind, .first = loss_first, .last = loss_last};
    if (mm_loss_encode(lpayload, &loss, loss_seq) != MM_OK) return 0u;
    if (off + MM_RECORD_HEADER_SIZE + MM_LOSS_SIZE > cap) return 0u;
    if (mm_record_header(out + off, MM_KIND_LOSS, loss_seq, loss_seq * 10u, 1u,
                         lpayload, MM_LOSS_SIZE) != MM_OK)
        return 0u;
    off += MM_RECORD_HEADER_SIZE;
    memcpy(out + off, lpayload, MM_LOSS_SIZE);
    off += MM_LOSS_SIZE;

    for (uint64_t seq = loss_seq + 1u; seq <= data_last; seq++) {
        uint8_t payload[8];
        for (unsigned j = 0; j < 8u; j++) payload[j] = (uint8_t)((seq >> (j * 8u)) & 0xffu);
        if (off + MM_RECORD_HEADER_SIZE + sizeof payload > cap) return 0u;
        if (mm_record_header(out + off, MM_KIND_DATA, seq, seq * 10u, 1u,
                             payload, sizeof payload) != MM_OK)
            return 0u;
        off += MM_RECORD_HEADER_SIZE;
        memcpy(out + off, payload, sizeof payload);
        off += sizeof payload;
    }
    return off;
}

static int test_multi_relay_gap_convergence(void)
{
    char org_dir[128] = "/tmp/mm-31-conv-org-XXXXXX";
    char cust_dir[128] = "/tmp/mm-31-conv-cust-XXXXXX";
    char dest_dir[128] = "/tmp/mm-31-conv-dest-XXXXXX";
    CHECK(mkdtemp(org_dir) && mkdtemp(cust_dir) && mkdtemp(dest_dir));

    const char *key = "walter\x1fradar\x1fld2450";
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY1 = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const uint8_t psk[] = "site-secret-mesh-key-2026";

    mm_journal_config ocfg = {{ORPHAN, 7u, key, strlen(key)}, MM_JOURNAL_ORIGIN, MM_DESTINATION, DEST, DEST, 0};
    mm_multi_options mopt = {
        .media = {{.dir = org_dir, .segment_bytes = 65536}},
        .medium_count = 1,
        .emit_gap_loss = true,
    };
    mm_journal *orphan_j = NULL;
    CHECK(mm_journal_open_multi(&orphan_j, &ocfg, &mopt) == MM_JOURNAL_OK);

    /* Append 1..160 on orphan with deterministic seq-encoded payloads. */
    for (uint64_t i = 1u; i <= 160u; i++) {
        uint8_t p[8];
        for (unsigned j = 0; j < 8u; j++) p[j] = (uint8_t)((i >> (j * 8u)) & 0xffu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, i * 1000u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == i);
    }

    int64_t utc = 1732900000000000LL;
    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY1, .destination = DEST, .max_streams = 4,
        .volume = {.segments = 16, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .clock_fn = fake_clock, .clock_ctx = &utc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    mm_journal_config dcfg = {{ORPHAN, 7u, key, strlen(key)}, MM_JOURNAL_RECEIVER, MM_DESTINATION, DEST, DEST, 0};
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);

    dest_ctx dc_relay = {dest, RELAY1, 0};
    dest_ctx dc_direct = {dest, ORPHAN, 0};

    mm_relay_orphan_config o_rcfg = {
        .journal = orphan_j,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 2048,
        .allow_custody = true, .allow_destination = true,
    };
    mm_relay_client_config r_cfg = {
        .relay_id = RELAY1, .expected_origin = ORPHAN, .expected_dest = DEST,
        .auth_mode = MM_RELAY_AUTH_PSK_HMAC,
        .key = psk, .key_len = sizeof psk - 1u,
        .hmac = test_hmac, .random = test_random,
        .max_batch_bytes = 2048, .max_rounds = 40,
        .accept = mm_custody_receive, .accept_ctx = store,
        .volatile_exchange = dest_exchange, .volatile_ctx = &dc_relay,
        .fallback_volatile = true,
        .clock_fn = fake_clock, .clock_ctx = &utc,
    };

    /* Step 1: R1 takes durable custody of 1..160. */
    mm_relay_orphan orphan;
    mm_relay_client relay;
    CHECK(mm_relay_orphan_init(&orphan, &o_rcfg));
    CHECK(mm_relay_client_init(&relay, &r_cfg));
    run_loopback(&orphan, &relay, 2048);
    CHECK(relay.complete && orphan.drained && !relay.used_volatile);
    CHECK(mm_journal_confirmed(orphan_j) == 160u);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 160u);

    /* Step 2: R1 uploads only 1..111 before LTE drops (3 batches of 37 records = 111;
     * batch 4 carrying 112..160 lands at dest via lost-reply / alternate path so dest
     * reaches 160 while R1's confirmed cursor stays at 111 with pending == 49). */
    mm_v1_batch probe_hdr = {
        .stream = ocfg.stream,
        .destination = DEST,
        .hop_count = 1u,
        .hops = {{RELAY1, utc, MM_TRANSPORT_BLE}},
        .count = 0u,
    };
    uint8_t hdr_tmp[128];
    size_t hdr_len = mm_v1_batch_header(hdr_tmp, sizeof hdr_tmp, &probe_hdr);
    CHECK(hdr_len > 0u);
    size_t cap_37 = hdr_len + 37u * (MM_RECORD_HEADER_SIZE + 8u);

    uint8_t lte_buf[4096];
    CHECK(cap_37 <= sizeof lte_buf);
    capped_dest_ctx cap_ctx = {
        .dest = dest, .sender = RELAY1,
        .max_ok_batches = 3u, .batches_seen = 0u,
        .deliver_then_drop_reply = false,
    };
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, capped_dest_exchange, &cap_ctx, lte_buf, cap_37, 20, &dres) == MM_JOURNAL_IO);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 111u);
    CHECK(mm_journal_prefix(dest) == 111u);
    CHECK(mm_custody_pending_records(store) == 49u);

    /* Deliver 112..160 to dest with lost HTTP reply so dest has 1..160 while R1 still holds 112..160. */
    cap_ctx.max_ok_batches = 0u;
    cap_ctx.batches_seen = 0u;
    cap_ctx.deliver_then_drop_reply = true;
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, capped_dest_exchange, &cap_ctx, lte_buf, sizeof lte_buf, 1, &dres) == MM_JOURNAL_IO);
    CHECK(mm_journal_prefix(dest) == 160u);
    CHECK(mm_custody_pending_records(store) == 49u);

    /* Step 3: Orphan appends 161..180 and delivers them to dest via another path (R2 / direct). */
    for (uint64_t i = 161u; i <= 180u; i++) {
        uint8_t p[8];
        for (unsigned j = 0; j < 8u; j++) p[j] = (uint8_t)((i >> (j * 8u)) & 0xffu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, i * 1000u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == i);
    }
    mm_send_result sr = {0};
    CHECK(mm_send_window(orphan_j, DEST, dest_exchange, &dc_direct, lte_buf, sizeof lte_buf, 10, &sr) == MM_JOURNAL_OK);
    CHECK(mm_journal_prefix(dest) == 180u);
    CHECK(mm_journal_confirmed(orphan_j) == 180u);

    /* Step 4: Orphan appends 181..200 and meets R1 again. R1's custody slot holds
     * non-drained 112..160 -> mm_custody_receive refuses 181..200 with MM_JOURNAL_FULL,
     * mm_relay_client falls back to volatile pass-through -> O advances to 200, R1 stays at 49 pending. */
    for (uint64_t i = 181u; i <= 200u; i++) {
        uint8_t p[8];
        for (unsigned j = 0; j < 8u; j++) p[j] = (uint8_t)((i >> (j * 8u)) & 0xffu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, i * 1000u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == i);
    }
    CHECK(mm_relay_orphan_init(&orphan, &o_rcfg));
    CHECK(mm_relay_client_init(&relay, &r_cfg));
    run_loopback(&orphan, &relay, 2048);
    CHECK(relay.complete && orphan.drained && relay.used_volatile);
    CHECK(mm_journal_confirmed(orphan_j) == 200u);
    CHECK(mm_journal_prefix(dest) == 200u);
    CHECK(mm_custody_pending_records(store) == 49u);

    /* Step 5: R1 drains 112..160 cleanly to pending == 0 and prunes the drained slot. */
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, dest_exchange, &dc_relay, lte_buf, sizeof lte_buf, 20, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 49u);
    CHECK(mm_custody_pending_records(store) == 0u);
    CHECK(mm_custody_prune_drained(store) == 1u);
    CHECK(mm_custody_stream_count(store) == 0u);

    /* Step 6: Orphan appends 201..220 -> enters R1 durable custody cleanly (!used_volatile),
     * then R1 drains 201..220 to dest. */
    for (uint64_t i = 201u; i <= 220u; i++) {
        uint8_t p[8];
        for (unsigned j = 0; j < 8u; j++) p[j] = (uint8_t)((i >> (j * 8u)) & 0xffu);
        uint64_t seq = 0;
        CHECK(mm_journal_append(orphan_j, MM_KIND_DATA, i * 1000u, 1u, p, sizeof p, &seq) == MM_JOURNAL_OK);
        CHECK(seq == i);
    }
    CHECK(mm_relay_orphan_init(&orphan, &o_rcfg));
    CHECK(mm_relay_client_init(&relay, &r_cfg));
    run_loopback(&orphan, &relay, 2048);
    CHECK(relay.complete && orphan.drained && !relay.used_volatile);
    CHECK(mm_journal_confirmed(orphan_j) == 220u);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 20u);

    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, dest_exchange, &dc_relay, lte_buf, sizeof lte_buf, 20, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 20u);
    CHECK(mm_custody_pending_records(store) == 0u);
    CHECK(mm_journal_prefix(dest) == 220u);

    /* Verify every single sequence 1..220 is present and readable on dest with intact payload. */
    for (uint64_t seq = 1u; seq <= 220u; seq++) {
        uint8_t raw[64];
        size_t used = 0;
        CHECK(mm_journal_read(dest, seq, raw, sizeof raw, &used) == MM_JOURNAL_OK);
        mm_record rec;
        size_t consumed = 0;
        CHECK(mm_record_decode(raw, used, &rec, &consumed) == MM_OK);
        CHECK(rec.kind == MM_KIND_DATA && rec.seq == seq && rec.len == 8u);
        CHECK(read_le64(rec.payload) == seq);
    }

    mm_journal_close(dest);
    mm_custody_close(store);
    mm_journal_close(orphan_j);
    CHECK(cleanup_dir(org_dir) == 0);
    CHECK(cleanup_dir(cust_dir) == 0);
    CHECK(cleanup_dir(dest_dir) == 0);
    return 0;
}

static int test_non_drained_contiguous_and_evicted_bridge(void)
{
    char cust_dir[128] = "/tmp/mm-31-bridge-cust-XXXXXX";
    char dest_dir[128] = "/tmp/mm-31-bridge-dest-XXXXXX";
    CHECK(mkdtemp(cust_dir) && mkdtemp(dest_dir));

    const char *key = "walter\x1fradar\x1fld2450";
    const uint64_t ORPHAN = 0x206ef1dcca28ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;
    const mm_stream stream = {ORPHAN, 7u, key, strlen(key)};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 2,
        .volume = {.segments = 16, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    mm_journal_config dcfg = {stream, MM_JOURNAL_RECEIVER, MM_DESTINATION, DEST, DEST, 0};
    mm_journal *dest = NULL;
    CHECK(mm_journal_open(&dest, dest_dir, &dcfg, true) == MM_JOURNAL_OK);

    uint8_t batch[4096], reply[MM_RECEIPT_MAX], lte_buf[4096];
    size_t blen = 0, rlen = 0;
    mm_receipt rcpt;

    /* Ingest 1..160 into custody in two batches (1..80, 81..160). */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 1u, 80u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 81u, 160u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 160u);
    CHECK(mm_custody_pending_records(store) == 160u);

    /* Drain only 1..111 (3 batches of 37) so slot is non-drained (cf = 111, hi = 160, pfx = 160). */
    mm_v1_batch probe_hdr = {
        .stream = stream, .destination = DEST, .hop_count = 1u,
        .hops = {{RELAY, 0, MM_TRANSPORT_BLE}}, .count = 0u,
    };
    uint8_t hdr_tmp[128];
    size_t hdr_len = mm_v1_batch_header(hdr_tmp, sizeof hdr_tmp, &probe_hdr);
    CHECK(hdr_len > 0u);
    size_t cap_37 = hdr_len + 37u * (MM_RECORD_HEADER_SIZE + 8u);
    capped_dest_ctx cap_ctx = {
        .dest = dest, .sender = RELAY, .max_ok_batches = 3u, .batches_seen = 0u,
        .deliver_then_drop_reply = false,
    };
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, capped_dest_exchange, &cap_ctx, lte_buf, cap_37, 20, &dres) == MM_JOURNAL_IO);
    CHECK(dres.records_confirmed == 111u && mm_custody_pending_records(store) == 49u);

    /* Overlapping/contiguous resend [150..170] is accepted into non-drained custody. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 150u, 170u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 170u);
    CHECK(mm_custody_pending_records(store) == 59u);

    /* Unbridged gap [181..185] is refused with MM_JOURNAL_FULL. */
    blen = build_test_batch(batch, sizeof batch, &stream, DEST, 181u, 185u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_FULL);
    CHECK(rlen == 0u && mm_custody_pending_records(store) == 59u);

    /* Partially bridged [181..185] with MM_LOSS_EVICTED(172..180) (missing 171) is still refused. */
    blen = build_loss_bridged_batch(batch, sizeof batch, &stream, DEST,
                                    181u, MM_LOSS_EVICTED, 172u, 180u, 185u);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_FULL);
    CHECK(rlen == 0u && mm_custody_pending_records(store) == 59u);

    /* Fully bridged [181..185] with MM_LOSS_EVICTED(171..180) at seq 181 is accepted! */
    blen = build_loss_bridged_batch(batch, sizeof batch, &stream, DEST,
                                    181u, MM_LOSS_EVICTED, 171u, 180u, 185u);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORPHAN, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_receipt_decode(reply, rlen, &rcpt) == MM_OK && rcpt.through == 185u);

    /* Drain cleanly to destination -> dest prefix == 185, custody pending == 0. */
    dest_ctx dc = {dest, RELAY, 0};
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, dest_exchange, &dc, lte_buf, sizeof lte_buf, 20, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 74u);
    CHECK(mm_journal_prefix(dest) == 185u);
    CHECK(mm_custody_pending_records(store) == 0u);

    mm_journal_close(dest);
    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    CHECK(cleanup_dir(dest_dir) == 0);
    return 0;
}

static int test_custody_drop_active_uncertain_and_invalid(void)
{
    char cust_dir[128] = "/tmp/mm-31-drop-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x6001ULL;
    const uint64_t ORIG_B = 0x6002ULL;
    const uint64_t ORIG_U = 0x6003ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 2u, key, key_len};
    const mm_stream st_u = {ORIG_U, 1u, key, key_len};

    char path_a[256], path_b[256], path_u[256];
    format_slot_mmv(path_a, cust_dir, &st_a);
    format_slot_mmv(path_b, cust_dir, &st_b);
    format_slot_mmv(path_u, cust_dir, &st_u);

    counting_alloc_ctx actx = {0};
    mm_allocator alloc = {counting_alloc_fn, counting_realloc_fn, counting_free_fn, &actx};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 4,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .allocator = &alloc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    /* Invalid arguments -> MM_JOURNAL_INVALID. */
    char too_long[MM_KEY_MAX + 2u];
    memset(too_long, 'k', MM_KEY_MAX + 1u);
    too_long[MM_KEY_MAX + 1u] = '\0';
    CHECK(mm_custody_drop(NULL, ORIG_A, 1u, key) == MM_JOURNAL_INVALID);
    CHECK(mm_custody_drop(store, 0u, 1u, key) == MM_JOURNAL_INVALID);
    CHECK(mm_custody_drop(store, ORIG_A, 0u, key) == MM_JOURNAL_INVALID);
    CHECK(mm_custody_drop(store, ORIG_A, 1u, NULL) == MM_JOURNAL_INVALID);
    CHECK(mm_custody_drop(store, ORIG_A, 1u, "") == MM_JOURNAL_INVALID);
    CHECK(mm_custody_drop(store, ORIG_A, 1u, too_long) == MM_JOURNAL_INVALID);

    /* Absent stream -> MM_JOURNAL_NOT_FOUND. */
    CHECK(mm_custody_drop(store, ORIG_A, 1u, key) == MM_JOURNAL_NOT_FOUND);

    uint8_t batch[512], reply[MM_RECEIPT_MAX];
    size_t blen = 0, rlen = 0;

    /* Populate active undelivered slots A (3 pending) and B (5 pending). */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 5u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 8u);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) == 0);

    /* Wrong generation or wrong key -> MM_JOURNAL_NOT_FOUND, nothing removed. */
    CHECK(mm_custody_drop(store, ORIG_A, 2u, key) == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_custody_drop(store, ORIG_A, 1u, "other\x1fmetric") == MM_JOURNAL_NOT_FOUND);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 8u);

    /* Drop active undelivered slot A -> OK, .mmv unlinked, B survives intact. */
    CHECK(mm_custody_drop(store, ORIG_A, 1u, key) == MM_JOURNAL_OK);
    CHECK(access(path_a, F_OK) != 0);
    CHECK(access(path_b, F_OK) == 0);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 5u);
    CHECK(mm_custody_drop(store, ORIG_A, 1u, key) == MM_JOURNAL_NOT_FOUND);

    /* Reopen store: A stays gone, B's 5 pending records survive and drain cleanly. */
    mm_custody_close(store);
    store = NULL;
    CHECK(actx.live == 0u);
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 5u);

    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    uint8_t lte_buf[2048];
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 5u);
    CHECK(mm_custody_pending_records(store) == 0u);

    /* Create an uncertain slot U and verify mm_custody_drop() removes it cleanly. */
    blen = build_test_batch(batch, sizeof batch, &st_u, DEST, 0u, 0u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_U, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(access(path_u, F_OK) == 0);

    blen = build_test_batch(batch, sizeof batch, &st_u, DEST, 1u, 3u, 0u, NULL);
    actx.fail_armed = true;
    actx.succeed_remaining = 1u;
    mm_journal_status ust = mm_custody_receive(store, ORIG_U, batch, blen, reply, sizeof reply, &rlen);
    actx.fail_armed = false;
    CHECK(ust == MM_JOURNAL_UNCERTAIN);
    CHECK(mm_custody_stream_count(store) == 2u);

    CHECK(mm_custody_drop(store, ORIG_U, 1u, key) == MM_JOURNAL_OK);
    CHECK(access(path_u, F_OK) != 0);
    CHECK(access(path_b, F_OK) == 0);
    CHECK(mm_custody_stream_count(store) == 1u);

    /* Reopen: only B remains. */
    mm_custody_close(store);
    store = NULL;
    CHECK(actx.live == 0u);
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 1u && mm_custody_pending_records(store) == 0u);

    mm_custody_close(store);
    CHECK(actx.live == 0u && actx.allocs == actx.frees);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

typedef struct {
    mm_custody_store *store;
    uint64_t dest_id;
    uint64_t trigger_origin;
    mm_stream inject_stream;
    bool injected;
    bool saw_reentrant_busy;
    bool saw_self_drop_busy;
    mm_journal_status inject_status;
    uint64_t seen_origins[8];
    size_t seen_count;
} shift_drain_ctx;

static mm_journal_status shift_drain_exchange(void *ctx, const uint8_t *data, size_t len,
                                              uint8_t *reply, size_t cap, size_t *reply_len)
{
    shift_drain_ctx *sc = ctx;
    mm_v1_batch b;
    size_t hlen = 0;
    uint64_t first = 0, last = 0;
    if (mm_v1_batch_validate(data, len, &b, &hlen, &first, &last) != MM_OK)
        return MM_JOURNAL_INVALID;

    if (sc->seen_count < 8u) sc->seen_origins[sc->seen_count++] = b.stream.origin;

    if (!sc->injected && b.stream.origin == sc->trigger_origin) {
        sc->injected = true;

        /* Re-entrant mm_custody_drain() MUST return MM_JOURNAL_BUSY. */
        uint8_t dummy[256];
        mm_custody_drain_result r2 = {0};
        if (mm_custody_drain(sc->store, shift_drain_exchange, sc, dummy, sizeof dummy, 1, &r2) == MM_JOURNAL_BUSY)
            sc->saw_reentrant_busy = true;

        /* Dropping the actively draining slot MUST return MM_JOURNAL_BUSY. */
        char kbuf[MM_KEY_MAX + 1u];
        memcpy(kbuf, b.stream.key, b.stream.key_len);
        kbuf[b.stream.key_len] = '\0';
        if (mm_custody_drop(sc->store, b.stream.origin, b.stream.generation, kbuf) == MM_JOURNAL_BUSY)
            sc->saw_self_drop_busy = true;

        /* Inject new stream D via mm_custody_receive(), evicting drained [0]=A and
         * shifting B->[0], C->[1], D->[2]. */
        uint8_t ibatch[512], ireply[MM_RECEIPT_MAX];
        size_t iblen = build_test_batch(ibatch, sizeof ibatch, &sc->inject_stream,
                                        sc->dest_id, 1u, 2u, 0u, NULL);
        size_t irlen = 0;
        sc->inject_status = mm_custody_receive(sc->store, sc->inject_stream.origin,
                                               ibatch, iblen, ireply, sizeof ireply, &irlen);
    }

    mm_receipt rcpt = {
        .stream = b.stream,
        .role = MM_DESTINATION,
        .issuer = sc->dest_id,
        .destination = sc->dest_id,
        .through = last,
    };
    *reply_len = mm_receipt_encode(reply, cap, &rcpt);
    return *reply_len ? MM_JOURNAL_OK : MM_JOURNAL_TOO_SMALL;
}

static int test_custody_drain_shift_safe_and_lru(void)
{
    char cust_dir[128] = "/tmp/mm-31-shift-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x7001ULL;
    const uint64_t ORIG_B = 0x7002ULL;
    const uint64_t ORIG_C = 0x7003ULL;
    const uint64_t ORIG_D = 0x7004ULL;
    const uint64_t ORIG_E = 0x7005ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};
    const mm_stream st_c = {ORIG_C, 1u, key, key_len};
    const mm_stream st_d = {ORIG_D, 1u, key, key_len};
    const mm_stream st_e = {ORIG_E, 1u, key, key_len};

    char path_a[256], path_b[256], path_c[256], path_d[256], path_e[256];
    format_slot_mmv(path_a, cust_dir, &st_a);
    format_slot_mmv(path_b, cust_dir, &st_b);
    format_slot_mmv(path_c, cust_dir, &st_c);
    format_slot_mmv(path_d, cust_dir, &st_d);
    format_slot_mmv(path_e, cust_dir, &st_e);

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 3,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX], lte_buf[2048];
    size_t blen = 0, rlen = 0;

    /* [0]=A drained. */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 2u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(mm_custody_pending_records(store) == 0u);

    /* [1]=B (3 pending), [2]=C (4 pending). */
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &st_c, DEST, 1u, 4u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_C, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 3u && mm_custody_pending_records(store) == 7u);

    /* Drain: inside B's exchange, receive D (2 pending) evicting A -> shifts B->[0], C->[1], D->[2]. */
    shift_drain_ctx sc = {
        .store = store,
        .dest_id = DEST,
        .trigger_origin = ORIG_B,
        .inject_stream = st_d,
        .inject_status = MM_JOURNAL_INVALID,
    };
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, shift_drain_exchange, &sc, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(sc.injected);
    CHECK(sc.saw_reentrant_busy);
    CHECK(sc.saw_self_drop_busy);
    CHECK(sc.inject_status == MM_JOURNAL_OK);
    CHECK(sc.seen_count == 3u);
    CHECK(sc.seen_origins[0] == ORIG_B && sc.seen_origins[1] == ORIG_C && sc.seen_origins[2] == ORIG_D);
    CHECK(dres.streams_drained == 3u && dres.records_confirmed == 9u);
    CHECK(mm_custody_pending_records(store) == 0u);
    CHECK(mm_custody_stream_count(store) == 3u);
    CHECK(access(path_a, F_OK) != 0);
    CHECK(access(path_b, F_OK) == 0 && access(path_c, F_OK) == 0 && access(path_d, F_OK) == 0);

    /* LRU accuracy: B was drained earliest, then C, then D.
     * Receiving E MUST evict B (oldest drained slot), NOT C! */
    blen = build_test_batch(batch, sizeof batch, &st_e, DEST, 1u, 2u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_E, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(access(path_b, F_OK) != 0);
    CHECK(access(path_c, F_OK) == 0 && access(path_d, F_OK) == 0 && access(path_e, F_OK) == 0);
    CHECK(mm_custody_stream_count(store) == 3u && mm_custody_pending_records(store) == 2u);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

typedef struct {
    mm_custody_store *store;
    uint64_t dest_id;
    uint64_t trigger_origin;
    uint64_t drop_origin;
    uint64_t drop_gen;
    const char *key;
    bool ran;
    bool self_busy;
    mm_journal_status other_drop_status;
} drop_during_drain_ctx;

static mm_journal_status drop_during_drain_exchange(void *ctx, const uint8_t *data, size_t len,
                                                    uint8_t *reply, size_t cap, size_t *reply_len)
{
    drop_during_drain_ctx *dc = ctx;
    mm_v1_batch b;
    size_t hlen = 0;
    uint64_t first = 0, last = 0;
    if (mm_v1_batch_validate(data, len, &b, &hlen, &first, &last) != MM_OK)
        return MM_JOURNAL_INVALID;

    if (!dc->ran && b.stream.origin == dc->trigger_origin) {
        dc->ran = true;
        dc->self_busy = (mm_custody_drop(dc->store, b.stream.origin, b.stream.generation, dc->key) == MM_JOURNAL_BUSY);
        dc->other_drop_status = mm_custody_drop(dc->store, dc->drop_origin, dc->drop_gen, dc->key);
    }

    mm_receipt rcpt = {
        .stream = b.stream,
        .role = MM_DESTINATION,
        .issuer = dc->dest_id,
        .destination = dc->dest_id,
        .through = last,
    };
    *reply_len = mm_receipt_encode(reply, cap, &rcpt);
    return *reply_len ? MM_JOURNAL_OK : MM_JOURNAL_TOO_SMALL;
}

static int test_custody_drop_during_drain_exchange(void)
{
    char cust_dir[128] = "/tmp/mm-31-dropdrain-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x8001ULL;
    const uint64_t ORIG_B = 0x8002ULL;
    const uint64_t ORIG_C = 0x8003ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};
    const mm_stream st_c = {ORIG_C, 1u, key, key_len};

    char path_a[256], path_b[256], path_c[256];
    format_slot_mmv(path_a, cust_dir, &st_a);
    format_slot_mmv(path_b, cust_dir, &st_b);
    format_slot_mmv(path_c, cust_dir, &st_c);

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 3,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX], lte_buf[2048];
    size_t blen = 0, rlen = 0;

    /* Populate A (3), B (3), C (3). */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    blen = build_test_batch(batch, sizeof batch, &st_c, DEST, 1u, 3u, 0u, NULL);
    CHECK(mm_custody_receive(store, ORIG_C, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 3u && mm_custody_pending_records(store) == 9u);

    /* During A's exchange: dropping A returns BUSY, dropping B succeeds -> C shifts left and still drains! */
    drop_during_drain_ctx ddc = {
        .store = store, .dest_id = DEST,
        .trigger_origin = ORIG_A, .drop_origin = ORIG_B, .drop_gen = 1u, .key = key,
        .other_drop_status = MM_JOURNAL_INVALID,
    };
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, drop_during_drain_exchange, &ddc, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(ddc.ran && ddc.self_busy && ddc.other_drop_status == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 2u && dres.records_confirmed == 6u);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 0u);
    CHECK(access(path_a, F_OK) == 0 && access(path_b, F_OK) != 0 && access(path_c, F_OK) == 0);

    mm_custody_close(store);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

static int test_custody_drain_surfaces_uncertain_and_drains_healthy(void)
{
    char cust_dir[128] = "/tmp/mm-31-drain-unc-XXXXXX";
    CHECK(mkdtemp(cust_dir) != NULL);

    const char *key = "walter\x1fradar\x1fld2450";
    const size_t key_len = strlen(key);
    const uint64_t ORIG_A = 0x9001ULL;
    const uint64_t ORIG_B = 0x9002ULL;
    const uint64_t RELAY  = 0x206ef1e29770ULL;
    const uint64_t DEST   = 5460545ULL;

    const mm_stream st_a = {ORIG_A, 1u, key, key_len};
    const mm_stream st_b = {ORIG_B, 1u, key, key_len};

    counting_alloc_ctx actx = {0};
    mm_allocator alloc = {counting_alloc_fn, counting_realloc_fn, counting_free_fn, &actx};

    mm_custody_store *store = NULL;
    mm_custody_options copt = {
        .relay_id = RELAY, .destination = DEST, .max_streams = 2,
        .volume = {.segments = 8, .segment_bytes = 4096, .retention = MM_KEEP_OLD},
        .allocator = &alloc,
    };
    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);

    uint8_t batch[512], reply[MM_RECEIPT_MAX], lte_buf[2048];
    size_t blen = 0, rlen = 0;

    /* Create slot A and induce MM_JOURNAL_UNCERTAIN (needs_reopen == true). */
    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 0u, 0u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);

    blen = build_test_batch(batch, sizeof batch, &st_a, DEST, 1u, 3u, 0u, NULL);
    CHECK(blen > 0u);
    actx.fail_armed = true;
    actx.succeed_remaining = 1u;
    mm_journal_status ust = mm_custody_receive(store, ORIG_A, batch, blen, reply, sizeof reply, &rlen);
    actx.fail_armed = false;
    CHECK(ust == MM_JOURNAL_UNCERTAIN);

    /* Create healthy pending slot B (4 pending records). */
    blen = build_test_batch(batch, sizeof batch, &st_b, DEST, 1u, 4u, 0u, NULL);
    CHECK(blen > 0u);
    CHECK(mm_custody_receive(store, ORIG_B, batch, blen, reply, sizeof reply, &rlen) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 4u);

    /* Drain MUST still drain healthy slot B AND return MM_JOURNAL_UNCERTAIN. */
    multi_dest_ctx md = {.dest_id = DEST, .deny_origin = 0u, .batches = 0u};
    mm_custody_drain_result dres = {0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_UNCERTAIN);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 4u);
    CHECK(mm_custody_pending_records(store) == 0u);

    /* Subsequent drain with no healthy pending slots still surfaces MM_JOURNAL_UNCERTAIN. */
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_UNCERTAIN);
    CHECK(dres.streams_drained == 0u && dres.records_confirmed == 0u);

    /* Reopen clears uncertain state and drains A's committed [1..3] cleanly with MM_JOURNAL_OK. */
    mm_custody_close(store);
    store = NULL;
    CHECK(actx.live == 0u);

    CHECK(mm_custody_open(&store, cust_dir, &copt) == MM_JOURNAL_OK);
    CHECK(mm_custody_stream_count(store) == 2u && mm_custody_pending_records(store) == 3u);
    dres = (mm_custody_drain_result){0};
    CHECK(mm_custody_drain(store, multi_dest_exchange, &md, lte_buf, sizeof lte_buf, 10, &dres) == MM_JOURNAL_OK);
    CHECK(dres.streams_drained == 1u && dres.records_confirmed == 3u);
    CHECK(mm_custody_pending_records(store) == 0u);

    mm_custody_close(store);
    CHECK(actx.live == 0u && actx.allocs == actx.frees);
    CHECK(cleanup_dir(cust_dir) == 0);
    return 0;
}

int main(void)
{
    if (test_durable_custody_reboot_and_drain() != 0) return 1;
    if (test_receipt_int64_max_guard() != 0) return 1;
    if (test_midstream_custody_anchor_reboot_and_drain() != 0) return 1;
    if (test_midstream_out_of_order_gap_in_active_window() != 0) return 1;
    if (test_custody_receive_prevalidation() != 0) return 1;
    if (test_custody_lru_eviction_and_full_protection() != 0) return 1;
    if (test_custody_prune_drained_and_allocator() != 0) return 1;
    if (test_custody_uncertain_slot_not_evicted_or_pruned() != 0) return 1;
    if (test_custody_prevalidate_oversized_and_bad_loss() != 0) return 1;
    if (test_custody_path_crc_collision_rejected() != 0) return 1;
    if (test_multi_relay_gap_convergence() != 0) return 1;
    if (test_non_drained_contiguous_and_evicted_bridge() != 0) return 1;
    if (test_custody_drop_active_uncertain_and_invalid() != 0) return 1;
    if (test_custody_drain_shift_safe_and_lru() != 0) return 1;
    if (test_custody_drop_during_drain_exchange() != 0) return 1;
    if (test_custody_drain_surfaces_uncertain_and_drains_healthy() != 0) return 1;
    return 0;
}
