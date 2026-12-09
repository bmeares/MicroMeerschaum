# Memory and stack budgets (ESP32-S3 / ESP-IDF)

Internal DRAM is the binding constraint on ESP32-S3 deployments running Wi-Fi, BLE (NimBLE), LTE, and LittleFS/FatFs concurrently. Every large buffer in MicroMeerschaum `v0.3.0` accepts caller-controlled placement via `mm_allocator` (`micromeerschaum/alloc.h`) or caller-provided storage, with ESP-IDF helpers in `micromeerschaum/esp_alloc.h` (`mm_esp_psram_allocator()`, `mm_esp_psram_prefer_allocator()`, `mm_esp_internal_allocator()`).

## ESP32-S3 SPI-flash stack rule

> **Important:** On ESP32-S3, FreeRTOS tasks that call ESP-IDF SPI-flash, NVS, or LittleFS write/erase APIs **must keep their task stack in internal DRAM** (`xTaskCreate` / `xTaskCreatePinnedToCore`), because SPI flash disables external PSRAM/flash cache during writes. Place **data buffers** (rings, session structs, SDU assembly buffers, batch buffers, custody handles) in PSRAM, and keep **flash-writing task stacks** in internal DRAM.

## Per-API struct, heap and stack budgets

Struct sizes below are measured on 64-bit host (`LP64`); 32-bit ESP32-S3 (`ILP32`) pointer fields are half the width so structs are equal or slightly smaller.

| API / Component | Struct `sizeof` (64-bit) | Heap / Buffer Placement | Internal DRAM Cost | Recommended Task Stack (Internal) |
|---|---|---|---|---|
| `mm_json` + `mm_action_stream_init` (+ optional `mm_json_checkpoint`) | `40 B` + `48 B` (`+ 40 B` per checkpoint) | Zero heap; caller scratch `128–256 B` (stack or PSRAM) | **0 B** heap | **+256–512 B** (no whole-reply stack buffer) |
| `mm_action_workspace` | `4,225 B` | Caller-owned (place in PSRAM) | **0 B** when PSRAM-placed | **~512 B** dispatch frame |
| `mm_action_shell` | `10,776 B` | Caller-owned (place in PSRAM) | **0 B** when PSRAM-placed | **~1 KiB** |
| `mm_device_session` | `12,456 B` | Caller-owned (place in PSRAM); outbound replies use `mm_json` (0 `cJSON` reply heap); inbound request `cJSON` parse is transient `<= 4 KiB` | Transient `~0.5–2 KiB` during request parse (0 if `cJSON_InitHooks` targets PSRAM) | **3–4 KiB** (plus Pipe callback stack) |
| `mm_session_gatt` (`ports/esp-idf/session_gatt.c`) | Static state `< 96 B` | `4,096 B` request buffer placed via `mm_session_gatt_options` (defaults to `mm_esp_psram_prefer_allocator()`; **4 KiB internal `.bss` removed in v0.3.0**) | **~128 B** static + worker task stack (`CONFIG_MICROMEERSCHAUM_SESSION_STACK`, default `8 KiB`, tunable via `options->stack_bytes`) | **4–6 KiB** (or `6–8 KiB` if actions touch NVS/LittleFS) |
| `mm_journal_open_volume_alloc` (`MMJV`) | Handle `~200 B` + `mm_volume` `~4,160 B` (4 KiB manifest) | All allocations routed through `allocator` (PSRAM); read caches at most 1 segment (`segment_bytes`) | **0 B** heap when PSRAM allocator is passed | **4 KiB** (internal, writes LittleFS/FAT) |
| `mm_journal_open_multi` (SD + flash `.mms`) | `mm_multi` `5,152 B` (two `240 B` medium slots with 16-entry oldest-segment caches, `32 B` read cursors, and a `4 KiB` bulk scan buffer) | All allocations routed through `allocator` (PSRAM); **zero whole-segment RAM cache** (bounded `4 KiB` streaming scan buffer shared by cold seeks and boot-tail CRC recovery) | **0 B** heap when PSRAM allocator is passed | **4–5 KiB** (internal, writes FatFs/LittleFS/NVS) |
| Multi-medium retirement path (`retire_oldest` on rollover) | No persistent allocation | **0 B** heap; **0** full-segment reads; at most 1 `opendir` per 15 retirements (cache refill uses 1 `DIR *` + `48 B` stack scalars) | **0 B** heap | **~384–448 B** (`432 B` measured on 64-bit: `char path[320]` + locals; reduced from `> 1 KiB` by removing `scan_segment_file`) |
| `mm_journal_reader` (streaming reader handle) | `72 B` (`64 B` internal state) | Caller-owned (stack or PSRAM), **0 B** heap in core (+ 1 open libc/VFS `FILE *` while active) | **0 B** core heap | **~352 B** read frame (`+ 72 B` if handle is on stack) |
| `mm_journal_multi_stats` vs `mm_journal_multi_usage` | Output: `112 B` (`mm_multi_stats`) / `32 B` (`mm_multi_usage`) | **0 B** core heap; `stats` is O(1) with **0** VFS calls; `usage` performs an explicit scan (1 `DIR *` + `stat()` per segment) | **0 B** core heap | `stats`: **`~56 B`**; `usage`: **`~528 B`** (`char path[320]` + `struct stat`) |
| `mm_buffered_journal` (`mm_ring`) | Handle `~144 B` + caller ring (e.g. `1 MiB`) + `16 KiB` flush chunk scratch | Ring + handle + flush scratch in PSRAM via `ring_buf` / `allocator` | **0 B** heap when PSRAM-placed | Producer: **+128 B** (lock-free); Writer task: **4–5 KiB** (internal) |
| `mm_send_window` / `mm_peer_batch` | Caller batch buffer (e.g. `32–56 KiB`, strictly `<= 60 KiB` for LTE) | Caller-owned (place in PSRAM); `MM_RECEIPT_MAX` (`256 B`) on stack | **0 B** heap | **~1 KiB** (+ HTTP/TLS client stack) |
| `mm_relay_orphan` / `mm_relay_client` | `104 B` / `464 B` + `32 B` assembler | Zero heap in core; caller places RX/TX work buffers (`32–36 KiB` each) in PSRAM | **0 B** heap | **~1 KiB** |
| `mm_custody_store` (multi-origin relay) | `136 B` + `256 B/slot` (incl. `last_used`, `drain_epoch`) + `~4.2 KiB/open origin MMJV` | All handles and `MMJV` manifests via `allocator` (PSRAM); LRU idle-slot eviction on `max_streams`, `mm_custody_prune_drained()`, `mm_custody_drop()`, and shift-safe `mm_custody_drain()` run with **0 B** core heap (+ transient `FILE *` during `custody.idx` rewrite) | **0 B** core heap when PSRAM allocator is passed (**0 B** core heap + transient `FILE *` during `custody.idx` rewrite) | **4–6 KiB** (internal, writes SD/flash) |

## BLE transport internal-RAM breakdown: NimBLE L2CAP CoC vs GATT

SRA's mesh relay supports both high-throughput L2CAP CoC (`ports/esp-idf/nimble_coc.c`, `CONFIG_MICROMEERSCHAUM_NIMBLE_COC`) and the existing GATT fallback (`ports/esp-idf/nimble.c`, `CONFIG_MICROMEERSCHAUM_NIMBLE`).

| Resource | NimBLE L2CAP CoC (`PSM 0x0093`, `MTU 2048`, `rx_credits = 4`) | NimBLE GATT fallback (`d9da0001-...`, `MTU 247`) |
|---|---|---|
| **Application RX/TX work buffers** (`2 × 36 KiB`) | **72 KiB in PSRAM** (via `mm_esp_psram_prefer_allocator()`) | Caller-supplied (`1 × 32 KiB` in PSRAM) |
| **CoC SDU `os_mempool` backing** (`(rx_credits + 2) × ~2,072 B`) | **~12.4 KiB in PSRAM** (allocated via `options->allocator`) | N/A (`244 B` stack value buffer) |
| **NimBLE host L2CAP CoC control blocks & ACL buffers** (`CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM=2`) | **~2–4 KiB** (PSRAM when `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`, else internal DRAM) | **~0.5 KiB** GATT service table |
| **FreeRTOS semaphores, RX queue & worker task** | **~0.5 KiB** kernel objects + `6 KiB` internal stack (only while orphan server worker is active; `0 B` when idle) | Runs on caller task; `~280 B` transient request struct per ATT op |
| **Sustained mesh drain throughput** | **~50–100 KiB/s** (`2046 B` payload/SDU) | **~8–16 KiB/s** (`235 B` payload/ATT write-with-response) |

> **Recommendation for ESP32-S3:** Set `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y` and `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` in `sdkconfig.defaults`, pass `mm_esp_psram_allocator()` to `mm_multi_options`, `mm_buffered_options`, `mm_custody_options`, and `mm_nimble_coc_options`, and keep `CONFIG_MICROMEERSCHAUM_NIMBLE=y` enabled if GATT fallback is required.

## Throughput and LTE 60 KiB batch limit

At an LD2450 sustained rate of **~335 B/s** (`~71 B/record` at ~4.7 records/s):

- **30 s flush window:** `~10 KiB` flushed per interval (`1 MiB` PSRAM ring holds `~50 min` of continuous target frames before overflow).
- **Segment roll rate:** `256 KiB` flash segments roll every `~12.5 min`; `1 MiB` SD segments roll every `~50 min`.
- **LTE 60 KiB limit:** Pass a caller buffer `<= 56 KiB` (e.g. `32 KiB` or `56 KiB` in PSRAM) to `mm_send_window()` and `mm_custody_drain()`, and `max_batch_bytes <= 32 KiB` to `mm_relay_orphan_config` / `mm_relay_client_config`. Every encoded `MMB1` batch is strictly bounded by that buffer capacity.
