// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_SESSION_GATT_H
#define MICROMEERSCHAUM_SESSION_GATT_H
#include "micromeerschaum/alloc.h"
#include "micromeerschaum/device_session.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*mm_session_peer_fn)(uint16_t handle, uint8_t address_type,
                                   const uint8_t identity_address[6], void *);

/* Optional placement and worker sizing for the management GATT service.
 * When request_buf is NULL, the 4 KiB frame buffer is allocated through
 * allocator (defaulting to PSRAM-preferred on ESP-IDF) instead of static DRAM. */
typedef struct {
    char *request_buf;             /* Optional caller-owned buffer (>= MM_SESSION_FRAME_MAX). */
    size_t request_cap;
    const mm_allocator *allocator; /* Used when request_buf is NULL. */
    size_t stack_bytes;            /* 0 uses CONFIG_MICROMEERSCHAUM_SESSION_STACK. */
    unsigned priority;             /* 0 uses tskIDLE_PRIORITY + 2. */
} mm_session_gatt_options;

/* Register once after NimBLE initialization and before host startup. A peer
 * must subscribe, satisfy link security, and pass the application enrollment
 * check on its resolved identity. One subscribed connection at a time.
 * The session is dedicated to this worker for the lifetime of the host. */
int mm_session_gatt_register(mm_device_session *, mm_session_peer_fn, void *user);
int mm_session_gatt_register_ex(mm_device_session *, mm_session_peer_fn, void *user,
                                const mm_session_gatt_options *options);

struct ble_gap_event;
/* Forward the application's GAP events, including subscribe and disconnect. */
void mm_session_gatt_event(const struct ble_gap_event *);
/* Invalidate partial input and queued replies when enrollment is revoked. */
void mm_session_gatt_revoke(uint16_t handle);

#ifdef __cplusplus
}
#endif
#endif
