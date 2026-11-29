// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/nimble_coc.h"
#include "micromeerschaum/esp_alloc.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_l2cap.h"
#include "os/os_mbuf.h"

#define DEFAULT_WORK_BYTES (36u * 1024u)
#define DEFAULT_TIMEOUT_MS 20000u

typedef struct {
    uint8_t *data;
    size_t len;
} sdu_item;

typedef struct {
    struct ble_l2cap_chan *chan;
    SemaphoreHandle_t connected;
    SemaphoreHandle_t tx_ready;
    QueueHandle_t rx_queue;
    const mm_allocator *alloc;
    struct os_mbuf_pool sdu_pool;
    struct os_mempool mem_pool;
    void *pool_backing;
    uint16_t mtu;
    uint16_t rx_credits;
    int status;
    bool closed;
} coc_link;

static int coc_alloc_pool(coc_link *link)
{
    uint16_t block = (uint16_t)OS_ALIGN(link->mtu + sizeof(struct os_mbuf), 4u);
    size_t count = (size_t)link->rx_credits + 2u;
    size_t bytes = (size_t)block * count;
    link->pool_backing = mm_alloc(link->alloc, bytes);
    if (!link->pool_backing) return BLE_HS_ENOMEM;
    int rc = os_mempool_init(&link->mem_pool, (int)count, block, link->pool_backing, "mm_coc");
    if (!rc) rc = os_mbuf_pool_init(&link->sdu_pool, &link->mem_pool, block, (uint16_t)count);
    return rc;
}

static void coc_free_pool(coc_link *link)
{
    mm_free(link->alloc, link->pool_backing);
    link->pool_backing = NULL;
}

static int coc_replenish(coc_link *link, struct ble_l2cap_chan *chan)
{
    struct os_mbuf *sdu = os_mbuf_get_pkthdr(&link->sdu_pool, 0);
    if (!sdu) return BLE_HS_ENOMEM;
    int rc = ble_l2cap_recv_ready(chan, sdu);
    if (rc) os_mbuf_free_chain(sdu);
    return rc;
}

static int coc_event_cb(struct ble_l2cap_event *ev, void *arg)
{
    coc_link *link = arg;
    switch (ev->type) {
    case BLE_L2CAP_EVENT_COC_CONNECTED:
        link->status = ev->connect.status;
        link->chan = ev->connect.chan;
        if (link->connected) xSemaphoreGive(link->connected);
        return 0;
    case BLE_L2CAP_EVENT_COC_DISCONNECTED:
        link->closed = true;
        if (link->connected) xSemaphoreGive(link->connected);
        if (link->tx_ready) xSemaphoreGive(link->tx_ready);
        return 0;
    case BLE_L2CAP_EVENT_COC_TX_UNSTALLED:
        if (link->tx_ready) xSemaphoreGive(link->tx_ready);
        return 0;
    case BLE_L2CAP_EVENT_COC_DATA_RECEIVED: {
        struct os_mbuf *om = ev->receive.sdu_rx;
        uint16_t len = om ? OS_MBUF_PKTLEN(om) : 0u;
        sdu_item item = {NULL, len};
        if (len) {
            item.data = mm_alloc(link->alloc, len);
            if (item.data && os_mbuf_copydata(om, 0, len, item.data) != 0) {
                mm_free(link->alloc, item.data);
                item.data = NULL;
            }
        }
        if (om) os_mbuf_free_chain(om);
        (void)coc_replenish(link, ev->receive.chan);
        if (item.data && xQueueSend(link->rx_queue, &item, 0) != pdTRUE)
            mm_free(link->alloc, item.data);
        return 0;
    }
    default:
        return 0;
    }
}

static bool coc_send_message(coc_link *link, const mm_relay_frame *f, uint32_t timeout_ms)
{
    size_t count = mm_relay_sdu_count(f->len, link->mtu);
    uint8_t *sdu_buf = mm_alloc(link->alloc, link->mtu);
    if (!sdu_buf) return false;
    bool ok = true;
    for (size_t i = 0; i < count && ok; i++) {
        size_t n = mm_relay_sdu_encode(f->type, f->data, f->len, i, link->mtu, sdu_buf);
        struct os_mbuf *om = os_mbuf_get_pkthdr(&link->sdu_pool, 0);
        if (!om || os_mbuf_append(om, sdu_buf, (uint16_t)n) != 0) {
            if (om) os_mbuf_free_chain(om);
            ok = false;
            break;
        }
        int rc = ble_l2cap_send(link->chan, om);
        if (rc == BLE_HS_ESTALLED) {
            if (xSemaphoreTake(link->tx_ready, pdMS_TO_TICKS(timeout_ms)) != pdTRUE || link->closed)
                ok = false;
        } else if (rc != 0) {
            os_mbuf_free_chain(om);
            ok = false;
        }
    }
    mm_free(link->alloc, sdu_buf);
    return ok;
}

static bool coc_recv_message(coc_link *link, mm_relay_assembler *asm_state, uint32_t timeout_ms)
{
    mm_relay_assembler_reset(asm_state);
    for (;;) {
        if (link->closed) return false;
        sdu_item item = {0};
        if (xQueueReceive(link->rx_queue, &item, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return false;
        mm_relay_asm_result r = mm_relay_assembler_feed(asm_state, item.data, item.len);
        mm_free(link->alloc, item.data);
        if (r == MM_RELAY_ASM_MESSAGE) return true;
        if (r == MM_RELAY_ASM_ERROR) return false;
    }
}

static void coc_drain_queue(coc_link *link)
{
    sdu_item item = {0};
    while (xQueueReceive(link->rx_queue, &item, 0) == pdTRUE) mm_free(link->alloc, item.data);
}

mm_journal_status mm_nimble_coc_drain(uint16_t conn_handle,
                                      mm_relay_client *client,
                                      const mm_nimble_coc_options *options)
{
    if (!client) return MM_JOURNAL_INVALID;
    uint16_t psm = (options && options->psm) ? options->psm : MM_NIMBLE_COC_DEFAULT_PSM;
    uint16_t mtu = (options && options->mtu) ? options->mtu : MM_NIMBLE_COC_DEFAULT_MTU;
    uint16_t credits = (options && options->rx_credits) ? options->rx_credits : MM_NIMBLE_COC_DEFAULT_CREDITS;
    uint32_t timeout = (options && options->timeout_ms) ? options->timeout_ms : DEFAULT_TIMEOUT_MS;
    size_t work_bytes = (options && options->work_buf_bytes) ? options->work_buf_bytes : DEFAULT_WORK_BYTES;
    const mm_allocator *alloc = (options && options->allocator) ? options->allocator : mm_esp_psram_prefer_allocator();

    coc_link link = {.alloc = alloc, .mtu = mtu, .rx_credits = credits, .status = -1};
    link.connected = xSemaphoreCreateBinary();
    link.tx_ready = xSemaphoreCreateBinary();
    link.rx_queue = xQueueCreate((UBaseType_t)(credits * 3u), sizeof(sdu_item));
    uint8_t *rx_buf = mm_alloc(alloc, work_bytes);
    uint8_t *tx_buf = mm_alloc(alloc, work_bytes);
    mm_journal_status status = MM_JOURNAL_IO;

    if (!link.connected || !link.tx_ready || !link.rx_queue || !rx_buf || !tx_buf ||
        coc_alloc_pool(&link) != 0) {
        status = MM_JOURNAL_NOMEM;
        goto cleanup;
    }
    struct os_mbuf *initial = os_mbuf_get_pkthdr(&link.sdu_pool, 0);
    if (!initial || ble_l2cap_connect(conn_handle, psm, mtu, initial, coc_event_cb, &link) != 0) {
        if (initial) os_mbuf_free_chain(initial);
        goto cleanup;
    }
    if (xSemaphoreTake(link.connected, pdMS_TO_TICKS(timeout)) != pdTRUE || link.status != 0 || !link.chan)
        goto cleanup;
    for (uint16_t i = 1; i < credits; i++) (void)coc_replenish(&link, link.chan);

    mm_relay_assembler asm_state;
    mm_relay_assembler_init(&asm_state, rx_buf, work_bytes);
    for (;;) {
        if (!coc_recv_message(&link, &asm_state, timeout)) break;
        mm_relay_frame out = {.data = tx_buf, .cap = work_bytes};
        mm_relay_action act = mm_relay_client_handle(client, asm_state.type,
                                                     asm_state.buf, asm_state.len, &out);
        if (act == MM_RELAY_ACT_SEND || act == MM_RELAY_ACT_SEND_CLOSE) {
            if (!coc_send_message(&link, &out, timeout)) break;
        }
        if (act == MM_RELAY_ACT_SEND_CLOSE || act == MM_RELAY_ACT_CLOSE) {
            status = client->complete ? MM_JOURNAL_OK : MM_JOURNAL_IO;
            break;
        }
    }
    if (link.chan && !link.closed) ble_l2cap_disconnect(link.chan);

cleanup:
    if (link.rx_queue) { coc_drain_queue(&link); vQueueDelete(link.rx_queue); }
    if (link.connected) vSemaphoreDelete(link.connected);
    if (link.tx_ready) vSemaphoreDelete(link.tx_ready);
    mm_free(alloc, rx_buf);
    mm_free(alloc, tx_buf);
    coc_free_pool(&link);
    return status;
}

/* Server (Orphan) registration state. */
static mm_nimble_coc_orphan_bind server_bind;
static void *server_bind_ctx;
static mm_nimble_coc_options server_opts;
static coc_link server_link;
static bool server_busy;

static void orphan_worker(void *arg)
{
    uint16_t conn_handle = (uint16_t)(uintptr_t)arg;
    const mm_allocator *alloc = server_link.alloc;
    size_t work_bytes = server_opts.work_buf_bytes ? server_opts.work_buf_bytes : DEFAULT_WORK_BYTES;
    uint32_t timeout = server_opts.timeout_ms ? server_opts.timeout_ms : DEFAULT_TIMEOUT_MS;
    uint8_t *rx_buf = mm_alloc(alloc, work_bytes);
    uint8_t *tx_buf = mm_alloc(alloc, work_bytes);
    mm_relay_orphan_config ocfg;
    mm_relay_orphan orphan;

    if (rx_buf && tx_buf && server_bind(server_bind_ctx, conn_handle, &ocfg) &&
        mm_relay_orphan_init(&orphan, &ocfg)) {
        mm_relay_frame out = {.data = tx_buf, .cap = work_bytes};
        if (mm_relay_orphan_hello(&orphan, &out) == MM_RELAY_ACT_SEND &&
            coc_send_message(&server_link, &out, timeout)) {
            mm_relay_assembler asm_state;
            mm_relay_assembler_init(&asm_state, rx_buf, work_bytes);
            while (coc_recv_message(&server_link, &asm_state, timeout)) {
                out = (mm_relay_frame){.data = tx_buf, .cap = work_bytes};
                mm_relay_action act = mm_relay_orphan_handle(&orphan, asm_state.type,
                                                             asm_state.buf, asm_state.len, &out);
                if (act == MM_RELAY_ACT_SEND || act == MM_RELAY_ACT_SEND_CLOSE) {
                    if (!coc_send_message(&server_link, &out, timeout)) break;
                }
                if (act == MM_RELAY_ACT_SEND_CLOSE || act == MM_RELAY_ACT_CLOSE) break;
            }
        }
    }
    if (server_link.chan && !server_link.closed) ble_l2cap_disconnect(server_link.chan);
    coc_drain_queue(&server_link);
    mm_free(alloc, rx_buf);
    mm_free(alloc, tx_buf);
    server_busy = false;
    vTaskDelete(NULL);
}

static int server_event_cb(struct ble_l2cap_event *ev, void *arg)
{
    (void)arg;
    if (ev->type == BLE_L2CAP_EVENT_COC_ACCEPT) {
        if (server_busy) return BLE_HS_EBUSY;
        server_busy = true;
        server_link.chan = ev->accept.chan;
        server_link.closed = false;
        struct os_mbuf *sdu = os_mbuf_get_pkthdr(&server_link.sdu_pool, 0);
        if (!sdu) { server_busy = false; return BLE_HS_ENOMEM; }
        int rc = ble_l2cap_recv_ready(ev->accept.chan, sdu);
        if (rc) { os_mbuf_free_chain(sdu); server_busy = false; return rc; }
        for (uint16_t i = 1; i < server_link.rx_credits; i++) (void)coc_replenish(&server_link, ev->accept.chan);
        if (xTaskCreate(orphan_worker, "mm_coc_srv", 6144, (void *)(uintptr_t)ev->accept.conn_handle,
                        tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
            server_busy = false;
            return BLE_HS_ENOMEM;
        }
        return 0;
    }
    return coc_event_cb(ev, &server_link);
}

int mm_nimble_coc_listen(mm_nimble_coc_orphan_bind bind, void *ctx,
                         const mm_nimble_coc_options *options)
{
    if (!bind || server_bind) return BLE_HS_EINVAL;
    server_opts = options ? *options : (mm_nimble_coc_options){0};
    uint16_t psm = server_opts.psm ? server_opts.psm : MM_NIMBLE_COC_DEFAULT_PSM;
    uint16_t mtu = server_opts.mtu ? server_opts.mtu : MM_NIMBLE_COC_DEFAULT_MTU;
    uint16_t credits = server_opts.rx_credits ? server_opts.rx_credits : MM_NIMBLE_COC_DEFAULT_CREDITS;
    const mm_allocator *alloc = server_opts.allocator ? server_opts.allocator : mm_esp_psram_prefer_allocator();

    server_link = (coc_link){.alloc = alloc, .mtu = mtu, .rx_credits = credits};
    server_link.tx_ready = xSemaphoreCreateBinary();
    server_link.rx_queue = xQueueCreate((UBaseType_t)(credits * 3u), sizeof(sdu_item));
    if (!server_link.tx_ready || !server_link.rx_queue || coc_alloc_pool(&server_link) != 0)
        return BLE_HS_ENOMEM;
    server_bind = bind;
    server_bind_ctx = ctx;
    return ble_l2cap_create_server(psm, mtu, server_event_cb, NULL);
}
