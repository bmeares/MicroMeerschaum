// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_RELAY_H
#define MICROMEERSCHAUM_RELAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "micromeerschaum/journal.h"
#include "micromeerschaum/sender.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MM_RELAY_PROTOCOL_VERSION 1u
#define MM_RELAY_NONCE_BYTES 16u
#define MM_RELAY_MAC_BYTES 32u
#define MM_RELAY_DEFAULT_BATCH_MAX (32u * 1024u)
#define MM_RELAY_DEFAULT_ROUNDS 20u

typedef enum {
    MM_RELAY_HELLO     = 1,
    MM_RELAY_AUTH      = 2,
    MM_RELAY_WELCOME   = 3,
    MM_RELAY_PULL      = 4,
    MM_RELAY_BATCH     = 5,
    MM_RELAY_RECEIPT   = 6,
    MM_RELAY_CONFIRMED = 7,
    MM_RELAY_BYE       = 8,
    MM_RELAY_ERROR     = 0x7F
} mm_relay_msg;

typedef enum {
    MM_RELAY_ERR_AUTH     = 1,
    MM_RELAY_ERR_PROTOCOL = 2,
    MM_RELAY_ERR_BUSY     = 3,
    MM_RELAY_ERR_FULL     = 4,
    MM_RELAY_ERR_REJECTED = 5
} mm_relay_error_code;

typedef enum {
    MM_RELAY_AUTH_BONDED   = 0, /* Transport link already authenticated (e.g. BLE bond). */
    MM_RELAY_AUTH_PSK_HMAC = 1  /* Mutual HMAC-SHA256 challenge-response with shared key. */
} mm_relay_auth_mode;

typedef enum {
    MM_RELAY_ACT_NONE = 0,
    MM_RELAY_ACT_SEND,
    MM_RELAY_ACT_SEND_CLOSE,
    MM_RELAY_ACT_CLOSE
} mm_relay_action;

/* Pluggable cryptographic primitives (e.g. mbedTLS HMAC-SHA256 + esp_fill_random). */
typedef void (*mm_relay_hmac_fn)(const uint8_t *key, size_t key_len,
                                 const uint8_t *msg, size_t msg_len,
                                 uint8_t out[MM_RELAY_MAC_BYTES], void *ctx);
typedef void (*mm_relay_random_fn)(uint8_t *out, size_t len, void *ctx);

typedef struct {
    mm_relay_msg type;
    uint8_t *data;
    size_t cap;
    size_t len;
} mm_relay_frame;

/* Transport-agnostic SDU framing (works over L2CAP CoC MTU 2048 or GATT MTU 247).
 * Each SDU carries [type (1 B), more_follows (1 B), payload (0..mtu-2 B)]. */
size_t mm_relay_sdu_count(size_t msg_len, size_t sdu_mtu);
size_t mm_relay_sdu_encode(mm_relay_msg type, const uint8_t *msg, size_t msg_len,
                           size_t index, size_t sdu_mtu, uint8_t *out);

typedef enum {
    MM_RELAY_ASM_PARTIAL = 0,
    MM_RELAY_ASM_MESSAGE = 1,
    MM_RELAY_ASM_ERROR   = 2
} mm_relay_asm_result;

typedef struct {
    uint8_t *buf; /* Caller-placed buffer (e.g. PSRAM). */
    size_t cap;
    size_t len;
    mm_relay_msg type;
    bool open;
} mm_relay_assembler;

void mm_relay_assembler_init(mm_relay_assembler *a, uint8_t *buf, size_t cap);
void mm_relay_assembler_reset(mm_relay_assembler *a);
mm_relay_asm_result mm_relay_assembler_feed(mm_relay_assembler *a, const uint8_t *sdu, size_t len);

/* Constant-time proof helper exposed for host/firmware interoperability checks. */
bool mm_relay_mac_equal(const uint8_t a[MM_RELAY_MAC_BYTES], const uint8_t b[MM_RELAY_MAC_BYTES]);

/* --- Orphan (Peripheral / Server) pull-drain session --- */
typedef struct {
    mm_journal *journal;
    mm_relay_auth_mode auth_mode;
    const uint8_t *key;
    size_t key_len;
    mm_relay_hmac_fn hmac;
    mm_relay_random_fn random;
    void *crypto_ctx;
    size_t max_batch_bytes; /* 0 -> MM_RELAY_DEFAULT_BATCH_MAX (32 KiB) */
    bool allow_custody;     /* Accept MM_CUSTODY receipts from authenticated relay. */
    bool allow_destination; /* Accept MM_DESTINATION receipts from volatile relay. */
} mm_relay_orphan_config;

typedef struct {
    mm_relay_orphan_config cfg;
    uint8_t nonce[MM_RELAY_NONCE_BYTES];
    uint64_t relay_id;
    bool greeted;
    bool authed;
    bool drained;
} mm_relay_orphan;

bool mm_relay_orphan_init(mm_relay_orphan *o, const mm_relay_orphan_config *cfg);
mm_relay_action mm_relay_orphan_hello(mm_relay_orphan *o, mm_relay_frame *out);
mm_relay_action mm_relay_orphan_handle(mm_relay_orphan *o, mm_relay_msg type,
                                       const uint8_t *data, size_t len, mm_relay_frame *out);

/* --- Relay (Central / Client) pull-drain session --- */
/* Accept one validated v1 batch from the authenticated orphan and write the
 * binary MMRC receipt (MM_CUSTODY or MM_DESTINATION) into reply.
 * Returning MM_JOURNAL_FULL triggers optional fallback to volatile_exchange. */
typedef mm_journal_status (*mm_relay_accept_fn)(void *ctx, uint64_t orphan_origin,
                                                const uint8_t *batch, size_t batch_len,
                                                uint8_t *reply, size_t reply_cap,
                                                size_t *reply_len);

typedef struct {
    uint64_t relay_id;
    uint64_t expected_origin;   /* 0 = accept any authorized origin */
    uint64_t expected_dest;     /* 0 = accept any destination */
    mm_relay_auth_mode auth_mode;
    const uint8_t *key;
    size_t key_len;
    mm_relay_hmac_fn hmac;
    mm_relay_random_fn random;
    void *crypto_ctx;
    size_t max_batch_bytes;     /* 0 -> MM_RELAY_DEFAULT_BATCH_MAX (<= LTE 60 KiB) */
    uint32_t max_rounds;        /* 0 -> MM_RELAY_DEFAULT_ROUNDS (20) */
    mm_relay_accept_fn accept;  /* Primary durable custody handler (optional if volatile set). */
    void *accept_ctx;
    mm_exchange_fn volatile_exchange; /* Optional volatile pass-through / fallback handler. */
    void *volatile_ctx;
    bool fallback_volatile;     /* Fall back to volatile_exchange when accept returns FULL. */
    mm_journal_clock clock_fn;  /* Optional UTC clock for volatile hop timestamp. */
    void *clock_ctx;
} mm_relay_client_config;

typedef enum {
    MM_RELAY_ST_HELLO = 0,
    MM_RELAY_ST_WELCOME,
    MM_RELAY_ST_BATCH,
    MM_RELAY_ST_CONFIRMED,
    MM_RELAY_ST_DONE
} mm_relay_client_state;

typedef struct {
    mm_relay_client_config cfg;
    mm_relay_client_state state;
    uint64_t orphan_origin;
    uint64_t orphan_generation;
    uint64_t orphan_dest;
    char orphan_key[MM_KEY_MAX];
    size_t orphan_key_len;
    uint64_t after;
    uint64_t orphan_high;
    uint8_t orphan_nonce[MM_RELAY_NONCE_BYTES];
    uint8_t relay_nonce[MM_RELAY_NONCE_BYTES];
    uint32_t rounds;
    uint64_t records_relayed;
    bool complete;
    bool used_volatile;
    const char *error;
} mm_relay_client;

bool mm_relay_client_init(mm_relay_client *c, const mm_relay_client_config *cfg);
mm_relay_action mm_relay_client_handle(mm_relay_client *c, mm_relay_msg type,
                                       const uint8_t *data, size_t len, mm_relay_frame *out);

#ifdef __cplusplus
}
#endif
#endif
