// SPDX-License-Identifier: Apache-2.0
#define _POSIX_C_SOURCE 200809L
#include "micromeerschaum/custody.h"
#include "micromeerschaum/peer.h"
#include "micromeerschaum/relay.h"

#include <dirent.h>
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

int main(void)
{
    if (test_durable_custody_reboot_and_drain() != 0) return 1;
    if (test_receipt_int64_max_guard() != 0) return 1;
    return 0;
}
