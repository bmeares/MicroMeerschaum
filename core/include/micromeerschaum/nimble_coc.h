// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_NIMBLE_COC_H
#define MICROMEERSCHAUM_NIMBLE_COC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "micromeerschaum/alloc.h"
#include "micromeerschaum/relay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Default L2CAP Connection-Oriented Channel PSM and SDU MTU matching Walter's
 * mesh link budget. Internal DRAM cost is documented in docs/memory-budgets.md:
 * NimBLE allocates CoC mbufs and L2CAP control blocks from NimBLE's host pool
 * (PSRAM-backed when CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y; otherwise
 * ~18 KiB internal DRAM for 8 x 2048 B SDUs). Application SDU assembly and
 * batch buffers are placed via allocator (default PSRAM-preferred). */
#define MM_NIMBLE_COC_DEFAULT_PSM 0x0093u
#define MM_NIMBLE_COC_DEFAULT_MTU 2048u
#define MM_NIMBLE_COC_DEFAULT_CREDITS 4u

typedef struct {
    uint16_t psm;                  /* 0 -> MM_NIMBLE_COC_DEFAULT_PSM (0x0093) */
    uint16_t mtu;                  /* 0 -> MM_NIMBLE_COC_DEFAULT_MTU (2048) */
    uint16_t rx_credits;           /* 0 -> MM_NIMBLE_COC_DEFAULT_CREDITS (4) */
    uint32_t timeout_ms;           /* Per-message exchange timeout (0 -> 20000 ms) */
    const mm_allocator *allocator; /* Placement for batch/assembly/SDU buffers (NULL -> PSRAM prefer) */
    size_t work_buf_bytes;         /* Frame assembly & tx buffer cap (0 -> 36 KiB) */
} mm_nimble_coc_options;

/* Register an L2CAP CoC server on the orphan (Peripheral) that drives
 * mm_relay_orphan over incoming channels on options->psm. */
typedef bool (*mm_nimble_coc_orphan_bind)(void *ctx, uint16_t conn_handle,
                                          mm_relay_orphan_config *cfg_out);
int mm_nimble_coc_listen(mm_nimble_coc_orphan_bind bind, void *ctx,
                         const mm_nimble_coc_options *options);

/* Run one complete pull-drain session as Central (Relay) over an already
 * connected BLE handle conn_handle, driving mm_relay_client to completion. */
mm_journal_status mm_nimble_coc_drain(uint16_t conn_handle,
                                      mm_relay_client *client,
                                      const mm_nimble_coc_options *options);

#ifdef __cplusplus
}
#endif
#endif
