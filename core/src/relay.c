// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/relay.h"
#include "micromeerschaum/peer.h"
#include "le.h"

#include <stdint.h>
#include <string.h>

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void compute_mac(mm_relay_hmac_fn hmac, void *ctx,
                        const uint8_t *key, size_t key_len,
                        const char *label, uint64_t origin, uint64_t relay_id,
                        const uint8_t orphan_nonce[MM_RELAY_NONCE_BYTES],
                        const uint8_t relay_nonce[MM_RELAY_NONCE_BYTES],
                        uint8_t out[MM_RELAY_MAC_BYTES])
{
    uint8_t msg[32 + 16 + 2 * MM_RELAY_NONCE_BYTES];
    size_t l = strlen(label);
    memcpy(msg, label, l);
    mm_put64(msg + l, origin);
    mm_put64(msg + l + 8u, relay_id);
    memcpy(msg + l + 16u, orphan_nonce, MM_RELAY_NONCE_BYTES);
    memcpy(msg + l + 16u + MM_RELAY_NONCE_BYTES, relay_nonce, MM_RELAY_NONCE_BYTES);
    hmac(key, key_len, msg, l + 16u + 2u * MM_RELAY_NONCE_BYTES, out, ctx);
}

bool mm_relay_mac_equal(const uint8_t a[MM_RELAY_MAC_BYTES], const uint8_t b[MM_RELAY_MAC_BYTES])
{
    uint8_t diff = 0;
    for (size_t i = 0; i < MM_RELAY_MAC_BYTES; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

size_t mm_relay_sdu_count(size_t msg_len, size_t sdu_mtu)
{
    if (sdu_mtu <= 2u) return 0u;
    size_t payload = sdu_mtu - 2u;
    return msg_len == 0u ? 1u : (msg_len + payload - 1u) / payload;
}

size_t mm_relay_sdu_encode(mm_relay_msg type, const uint8_t *msg, size_t msg_len,
                           size_t index, size_t sdu_mtu, uint8_t *out)
{
    if (!out || sdu_mtu <= 2u) return 0u;
    size_t payload = sdu_mtu - 2u;
    size_t count = mm_relay_sdu_count(msg_len, sdu_mtu);
    if (index >= count) return 0u;
    size_t at = index * payload;
    size_t n = at >= msg_len ? 0u : (msg_len - at < payload ? msg_len - at : payload);
    out[0] = (uint8_t)type;
    out[1] = (uint8_t)(index + 1u < count ? 1u : 0u);
    if (n && msg) memcpy(out + 2u, msg + at, n);
    return 2u + n;
}

void mm_relay_assembler_init(mm_relay_assembler *a, uint8_t *buf, size_t cap)
{
    if (!a) return;
    *a = (mm_relay_assembler){.buf = buf, .cap = cap};
}

void mm_relay_assembler_reset(mm_relay_assembler *a)
{
    if (!a) return;
    a->len = 0;
    a->open = false;
}

mm_relay_asm_result mm_relay_assembler_feed(mm_relay_assembler *a, const uint8_t *sdu, size_t len)
{
    if (!a || !a->buf || !sdu || len < 2u || sdu[1] > 1u) {
        mm_relay_assembler_reset(a);
        return MM_RELAY_ASM_ERROR;
    }
    size_t held = a->open ? a->len : 0u;
    size_t plen = len - 2u;
    if ((a->open && (mm_relay_msg)sdu[0] != a->type) || plen > a->cap - held) {
        mm_relay_assembler_reset(a);
        return MM_RELAY_ASM_ERROR;
    }
    if (!a->open) {
        a->type = (mm_relay_msg)sdu[0];
        a->len = 0u;
        a->open = true;
    }
    if (plen) memcpy(a->buf + a->len, sdu + 2u, plen);
    a->len += plen;
    if (sdu[1] == 1u) return MM_RELAY_ASM_PARTIAL;
    a->open = false;
    return MM_RELAY_ASM_MESSAGE;
}

static mm_relay_action send_error(mm_relay_error_code code, mm_relay_frame *out)
{
    out->type = MM_RELAY_ERROR;
    if (out->cap >= 1u) {
        out->data[0] = (uint8_t)code;
        out->len = 1u;
    } else {
        out->len = 0u;
    }
    return MM_RELAY_ACT_SEND_CLOSE;
}

bool mm_relay_orphan_init(mm_relay_orphan *o, const mm_relay_orphan_config *cfg)
{
    if (!o || !cfg || !cfg->journal) return false;
    if (cfg->auth_mode == MM_RELAY_AUTH_PSK_HMAC && (!cfg->hmac || !cfg->random || !cfg->key || !cfg->key_len))
        return false;
    if (!cfg->allow_custody && !cfg->allow_destination) return false;
    *o = (mm_relay_orphan){.cfg = *cfg};
    if (!o->cfg.max_batch_bytes) o->cfg.max_batch_bytes = MM_RELAY_DEFAULT_BATCH_MAX;
    return true;
}

mm_relay_action mm_relay_orphan_hello(mm_relay_orphan *o, mm_relay_frame *out)
{
    if (!o || !out || !out->data) return MM_RELAY_ACT_CLOSE;
    const mm_journal_config *jc = mm_journal_config_get(o->cfg.journal);
    size_t need = 2u + 8u * 5u + 2u + jc->stream.key_len + MM_RELAY_NONCE_BYTES;
    if (out->cap < need) return send_error(MM_RELAY_ERR_PROTOCOL, out);

    if (o->cfg.random) o->cfg.random(o->nonce, MM_RELAY_NONCE_BYTES, o->cfg.crypto_ctx);
    else memset(o->nonce, 0, MM_RELAY_NONCE_BYTES);
    o->greeted = true;
    o->authed = (o->cfg.auth_mode == MM_RELAY_AUTH_BONDED);

    uint8_t *p = out->data;
    p[0] = MM_RELAY_PROTOCOL_VERSION;
    p[1] = (uint8_t)o->cfg.auth_mode;
    mm_put64(p + 2u, jc->stream.origin);
    mm_put64(p + 10u, jc->stream.generation);
    mm_put64(p + 18u, jc->destination);
    mm_put64(p + 26u, mm_journal_confirmed(o->cfg.journal));
    mm_put64(p + 34u, mm_journal_high(o->cfg.journal));
    put16(p + 42u, (uint16_t)jc->stream.key_len);
    memcpy(p + 44u, jc->stream.key, jc->stream.key_len);
    memcpy(p + 44u + jc->stream.key_len, o->nonce, MM_RELAY_NONCE_BYTES);
    out->type = MM_RELAY_HELLO;
    out->len = need;
    return MM_RELAY_ACT_SEND;
}

mm_relay_action mm_relay_orphan_handle(mm_relay_orphan *o, mm_relay_msg type,
                                       const uint8_t *data, size_t len, mm_relay_frame *out)
{
    if (!o || !out || !out->data || !o->greeted) return send_error(MM_RELAY_ERR_PROTOCOL, out);
    const mm_journal_config *jc = mm_journal_config_get(o->cfg.journal);

    if (!o->authed) {
        if (type != MM_RELAY_AUTH || len != 8u + MM_RELAY_NONCE_BYTES + MM_RELAY_MAC_BYTES ||
            !o->cfg.key || !o->cfg.key_len || !o->cfg.hmac)
            return send_error(MM_RELAY_ERR_AUTH, out);
        uint64_t relay_id = mm_get64(data);
        if (!relay_id || relay_id == jc->stream.origin) return send_error(MM_RELAY_ERR_AUTH, out);
        const uint8_t *rnonce = data + 8u;
        const uint8_t *rmac = data + 8u + MM_RELAY_NONCE_BYTES;
        uint8_t expect[MM_RELAY_MAC_BYTES];
        compute_mac(o->cfg.hmac, o->cfg.crypto_ctx, o->cfg.key, o->cfg.key_len,
                    "mm-relay1 relay", jc->stream.origin, relay_id, o->nonce, rnonce, expect);
        if (!mm_relay_mac_equal(expect, rmac)) return send_error(MM_RELAY_ERR_AUTH, out);
        o->authed = true;
        o->relay_id = relay_id;
        if (out->cap < MM_RELAY_MAC_BYTES) return send_error(MM_RELAY_ERR_PROTOCOL, out);
        compute_mac(o->cfg.hmac, o->cfg.crypto_ctx, o->cfg.key, o->cfg.key_len,
                    "mm-relay1 orphan", jc->stream.origin, relay_id, o->nonce, rnonce, out->data);
        out->type = MM_RELAY_WELCOME;
        out->len = MM_RELAY_MAC_BYTES;
        return MM_RELAY_ACT_SEND;
    }

    if (type == MM_RELAY_AUTH && o->cfg.auth_mode == MM_RELAY_AUTH_BONDED) {
        if (len < 8u) return send_error(MM_RELAY_ERR_PROTOCOL, out);
        o->relay_id = mm_get64(data);
        out->type = MM_RELAY_WELCOME;
        out->len = 0u;
        return MM_RELAY_ACT_SEND;
    }

    switch (type) {
    case MM_RELAY_PULL: {
        if (len != 12u) return send_error(MM_RELAY_ERR_PROTOCOL, out);
        uint64_t after = mm_get64(data);
        uint32_t req_max = mm_get32(data + 8u);
        size_t cap = out->cap;
        if (req_max < cap) cap = req_max;
        if (o->cfg.max_batch_bytes < cap) cap = o->cfg.max_batch_bytes;
        uint64_t high = mm_journal_high(o->cfg.journal);
        if (after > high) after = high;
        size_t used = 0;
        mm_journal_status st = mm_peer_batch(o->cfg.journal, after, UINT32_MAX,
                                             out->data, cap, &used);
        if (st == MM_JOURNAL_BUSY) return send_error(MM_RELAY_ERR_BUSY, out);
        if (st != MM_JOURNAL_OK) return send_error(MM_RELAY_ERR_PROTOCOL, out);
        out->type = MM_RELAY_BATCH;
        out->len = used;
        return MM_RELAY_ACT_SEND;
    }
    case MM_RELAY_RECEIPT: {
        mm_receipt rcpt;
        if (mm_receipt_decode(data, len, &rcpt) != MM_OK)
            return send_error(MM_RELAY_ERR_PROTOCOL, out);
        if (rcpt.through > (uint64_t)INT64_MAX)
            return send_error(MM_RELAY_ERR_REJECTED, out);
        mm_journal_status st = MM_JOURNAL_CONFLICT;
        if (rcpt.role == MM_CUSTODY && o->cfg.allow_custody) {
            st = mm_journal_confirm_custody(o->cfg.journal, o->relay_id, &rcpt);
        } else if (rcpt.role == MM_DESTINATION && o->cfg.allow_destination) {
            st = mm_journal_confirm(o->cfg.journal, &rcpt);
        }
        if (st != MM_JOURNAL_OK) return send_error(MM_RELAY_ERR_REJECTED, out);
        if (out->cap < 8u) return send_error(MM_RELAY_ERR_PROTOCOL, out);
        mm_put64(out->data, mm_journal_confirmed(o->cfg.journal));
        out->type = MM_RELAY_CONFIRMED;
        out->len = 8u;
        return MM_RELAY_ACT_SEND;
    }
    case MM_RELAY_BYE:
        if (len == 1u && data[0] == 1u) o->drained = true;
        return MM_RELAY_ACT_CLOSE;
    default:
        return send_error(MM_RELAY_ERR_PROTOCOL, out);
    }
}

/* Rewrite a validated v1 batch in-place/copy to append the relay's own BLE hop
 * for volatile pass-through forwarding. */
static size_t append_v1_hop(const uint8_t *batch_in, size_t len, uint8_t *out, size_t cap,
                            uint64_t relay_id, int64_t now_us)
{
    mm_v1_batch b;
    size_t hlen = 0;
    uint64_t first = 0, last = 0;
    if (mm_v1_batch_validate(batch_in, len, &b, &hlen, &first, &last) != MM_OK) return 0u;
    if (b.hop_count >= MM_BATCH_MAX_HOPS) return 0u;
    b.hops[b.hop_count++] = (mm_hop){relay_id, now_us, MM_TRANSPORT_BLE};
    size_t new_hlen = mm_v1_batch_header(out, cap, &b);
    size_t rec_bytes = len - hlen;
    if (!new_hlen || rec_bytes > cap - new_hlen) return 0u;
    if (rec_bytes) memcpy(out + new_hlen, batch_in + hlen, rec_bytes);
    return new_hlen + rec_bytes;
}

static mm_relay_action client_fail(mm_relay_client *c, const char *why, mm_relay_frame *out)
{
    c->error = why;
    c->state = MM_RELAY_ST_DONE;
    out->type = MM_RELAY_BYE;
    if (out->cap >= 1u) { out->data[0] = 0u; out->len = 1u; }
    else out->len = 0u;
    return MM_RELAY_ACT_SEND_CLOSE;
}

static mm_relay_action send_pull(mm_relay_client *c, mm_relay_frame *out)
{
    if (out->cap < 12u) return client_fail(c, "buffer", out);
    mm_put64(out->data, c->after);
    mm_put32(out->data + 8u, (uint32_t)c->cfg.max_batch_bytes);
    out->type = MM_RELAY_PULL;
    out->len = 12u;
    c->state = MM_RELAY_ST_BATCH;
    return MM_RELAY_ACT_SEND;
}

bool mm_relay_client_init(mm_relay_client *c, const mm_relay_client_config *cfg)
{
    if (!c || !cfg || !cfg->relay_id) return false;
    if (!cfg->accept && !cfg->volatile_exchange) return false;
    if (cfg->auth_mode == MM_RELAY_AUTH_PSK_HMAC && (!cfg->hmac || !cfg->random || !cfg->key || !cfg->key_len))
        return false;
    *c = (mm_relay_client){.cfg = *cfg, .state = MM_RELAY_ST_HELLO};
    if (!c->cfg.max_batch_bytes) c->cfg.max_batch_bytes = MM_RELAY_DEFAULT_BATCH_MAX;
    if (!c->cfg.max_rounds) c->cfg.max_rounds = MM_RELAY_DEFAULT_ROUNDS;
    return true;
}

mm_relay_action mm_relay_client_handle(mm_relay_client *c, mm_relay_msg type,
                                       const uint8_t *data, size_t len, mm_relay_frame *out)
{
    if (!c || !out || !out->data) return MM_RELAY_ACT_CLOSE;
    if (type == MM_RELAY_ERROR) {
        c->error = (len == 1u && data[0] == MM_RELAY_ERR_AUTH) ? "refused: auth" : "peer error";
        c->state = MM_RELAY_ST_DONE;
        return MM_RELAY_ACT_CLOSE;
    }
    switch (c->state) {
    case MM_RELAY_ST_HELLO: {
        if (type != MM_RELAY_HELLO || len < 44u + MM_RELAY_NONCE_BYTES)
            return client_fail(c, "protocol", out);
        if (data[0] != MM_RELAY_PROTOCOL_VERSION || data[1] != (uint8_t)c->cfg.auth_mode)
            return client_fail(c, "version/auth", out);
        uint16_t klen = get16(data + 42u);
        if (!klen || klen > MM_KEY_MAX || len != 44u + (size_t)klen + MM_RELAY_NONCE_BYTES)
            return client_fail(c, "protocol", out);
        c->orphan_origin = mm_get64(data + 2u);
        c->orphan_generation = mm_get64(data + 10u);
        c->orphan_dest = mm_get64(data + 18u);
        c->after = mm_get64(data + 26u);
        c->orphan_high = mm_get64(data + 34u);
        c->orphan_key_len = klen;
        memcpy(c->orphan_key, data + 44u, klen);
        memcpy(c->orphan_nonce, data + 44u + klen, MM_RELAY_NONCE_BYTES);

        if ((c->cfg.expected_origin && c->orphan_origin != c->cfg.expected_origin) ||
            (c->cfg.expected_dest && c->orphan_dest != c->cfg.expected_dest) ||
            c->orphan_origin == c->cfg.relay_id)
            return client_fail(c, "origin", out);

        if (c->cfg.auth_mode == MM_RELAY_AUTH_BONDED) {
            if (out->cap < 8u) return client_fail(c, "buffer", out);
            mm_put64(out->data, c->cfg.relay_id);
            out->type = MM_RELAY_AUTH;
            out->len = 8u;
            c->state = MM_RELAY_ST_WELCOME;
            return MM_RELAY_ACT_SEND;
        }
        if (out->cap < 8u + MM_RELAY_NONCE_BYTES + MM_RELAY_MAC_BYTES)
            return client_fail(c, "buffer", out);
        c->cfg.random(c->relay_nonce, MM_RELAY_NONCE_BYTES, c->cfg.crypto_ctx);
        mm_put64(out->data, c->cfg.relay_id);
        memcpy(out->data + 8u, c->relay_nonce, MM_RELAY_NONCE_BYTES);
        compute_mac(c->cfg.hmac, c->cfg.crypto_ctx, c->cfg.key, c->cfg.key_len,
                    "mm-relay1 relay", c->orphan_origin, c->cfg.relay_id,
                    c->orphan_nonce, c->relay_nonce, out->data + 8u + MM_RELAY_NONCE_BYTES);
        out->type = MM_RELAY_AUTH;
        out->len = 8u + MM_RELAY_NONCE_BYTES + MM_RELAY_MAC_BYTES;
        c->state = MM_RELAY_ST_WELCOME;
        return MM_RELAY_ACT_SEND;
    }
    case MM_RELAY_ST_WELCOME: {
        if (type != MM_RELAY_WELCOME) return client_fail(c, "protocol", out);
        if (c->cfg.auth_mode == MM_RELAY_AUTH_PSK_HMAC) {
            uint8_t expect[MM_RELAY_MAC_BYTES];
            compute_mac(c->cfg.hmac, c->cfg.crypto_ctx, c->cfg.key, c->cfg.key_len,
                        "mm-relay1 orphan", c->orphan_origin, c->cfg.relay_id,
                        c->orphan_nonce, c->relay_nonce, expect);
            if (len != MM_RELAY_MAC_BYTES || !mm_relay_mac_equal(expect, data))
                return client_fail(c, "orphan auth", out);
        }
        return send_pull(c, out);
    }
    case MM_RELAY_ST_BATCH: {
        if (type != MM_RELAY_BATCH) return client_fail(c, "protocol", out);
        mm_v1_batch batch;
        size_t hlen = 0;
        uint64_t first = 0, last = 0;
        if (mm_v1_batch_validate(data, len, &batch, &hlen, &first, &last) != MM_OK ||
            batch.stream.origin != c->orphan_origin ||
            batch.stream.generation != c->orphan_generation ||
            batch.destination != c->orphan_dest)
            return client_fail(c, "bad batch", out);
        if (batch.count == 0u) {
            c->complete = true;
            c->state = MM_RELAY_ST_DONE;
            out->type = MM_RELAY_BYE;
            out->data[0] = 1u;
            out->len = 1u;
            return MM_RELAY_ACT_SEND_CLOSE;
        }
        size_t rcpt_len = 0;
        mm_journal_status st = MM_JOURNAL_FULL;
        if (c->cfg.accept) {
            st = c->cfg.accept(c->cfg.accept_ctx, c->orphan_origin, data, len,
                               out->data, out->cap, &rcpt_len);
        }
        if ((st == MM_JOURNAL_FULL && c->cfg.fallback_volatile && c->cfg.volatile_exchange) ||
            (!c->cfg.accept && c->cfg.volatile_exchange)) {
            /* Forward live with relay BLE hop appended (using out->data as temp
             * only if separate, so copy into out->data first, then exchange into
             * stack receipt buffer and copy back). */
            int64_t now = c->cfg.clock_fn ? c->cfg.clock_fn(c->cfg.clock_ctx) : 0;
            size_t grown = append_v1_hop(data, len, out->data, out->cap, c->cfg.relay_id, now);
            if (!grown) return client_fail(c, "hop overflow", out);
            uint8_t rcpt[MM_RECEIPT_MAX];
            st = c->cfg.volatile_exchange(c->cfg.volatile_ctx, out->data, grown,
                                          rcpt, sizeof rcpt, &rcpt_len);
            if (st == MM_JOURNAL_OK && rcpt_len <= out->cap) {
                memcpy(out->data, rcpt, rcpt_len);
                c->used_volatile = true;
            }
        }
        if (st != MM_JOURNAL_OK || !rcpt_len) return client_fail(c, st == MM_JOURNAL_FULL ? "full" : "accept", out);
        out->type = MM_RELAY_RECEIPT;
        out->len = rcpt_len;
        c->state = MM_RELAY_ST_CONFIRMED;
        return MM_RELAY_ACT_SEND;
    }
    case MM_RELAY_ST_CONFIRMED: {
        if (type != MM_RELAY_CONFIRMED || len != 8u) return client_fail(c, "protocol", out);
        uint64_t acked = mm_get64(data);
        if (acked <= c->after) return client_fail(c, "stalled", out);
        c->records_relayed += (acked - c->after);
        c->after = acked;
        if (++c->rounds >= c->cfg.max_rounds) return client_fail(c, "round limit", out);
        return send_pull(c, out);
    }
    case MM_RELAY_ST_DONE:
        return MM_RELAY_ACT_CLOSE;
    }
    return MM_RELAY_ACT_CLOSE;
}
