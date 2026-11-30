---
status: accepted
reopens: 0003-ship-a-single-medium-device-journal
extends:
  - 0005-support-ble-custody-and-micropython
  - 0012-share-device-actions-across-entry-points
  - 0013-expose-configured-pipes-as-a-host-instance
---

# Multi-medium buffered journal, streaming output, caller-placed memory and pull-drain relay custody

_Reopens [ADR 0003](0003-ship-a-single-medium-device-journal.md) (single-medium device journal)._

## Context

[ADR 0003](0003-ship-a-single-medium-device-journal.md) kept RAM buffering, media selection and card replacement in device firmware while MicroMeerschaum owned single-medium recovery. In production ESP32-S3 deployments (Swamp Rabbit Analytics firmware 3, `trail-counter#279`), that boundary forced firmware to build a parallel journal engine (~900 LOC covering a 1 MiB PSRAM ring flushed every 30 s, SD/LittleFS segment directories, 3-flush SD failover, CID card hold-off, multi-medium reads, skipped-sequence accounting and a server-matched sequence floor), custom BLE L2CAP mesh wire code, and 29 custom console handlers.

Meanwhile, internal DRAM on ESP32-S3 is the binding constraint (down to 68 B free in the field before stack and heap tuning). Three aspects of MicroMeerschaum v0.2.1 conflict with tight internal-DRAM budgets:

1. **Whole-reply buffering and heap DOMs.** `mm_action_output` truncates instead of streaming when full, `mm_device_session` builds `cJSON` DOM trees on the default heap and prints whole replies into a 4 KiB buffer, and `ports/esp-idf/session_gatt.c` reserves a 4 KiB static `request` buffer in internal `.bss`.
2. **Implicit default-heap allocations and whole-segment caching.** `core/storage/journal.c` and `volume.c` call `malloc`/`calloc`/`realloc` directly (landing in internal DRAM on ESP-IDF) and `journal.c` caches an entire segment (up to 1 MiB) in RAM for reads.
3. **Origin-push-only BLE custody.** `mm_gatt` / `mm_nimble` assumes the origin connects as BLE Central and pushes over GATT. Battery-constrained orphans advertise passively while a powered relay connects as Central to pull-drain batches at higher throughput.

Sustained sensor ingestion is ~335 B/s (~10 KiB per 30 s flush, ~29 MiB/day), and LTE modems cap HTTP request bodies at 60 KiB.

## Decision

MicroMeerschaum `v0.3.0` will own six portable capabilities so firmware keeps only board/sensor-specific code:

### 1. Bounded, streaming structured-output writer (`mm_json`)

Add a portable, zero-heap streaming JSON writer (`micromeerschaum/json.h`) with a fixed stack state (~64 B, 16-level nesting bitmask) that formats RFC 8259 JSON directly into an `mm_action_output` sink:

- Enable auto-flushing streaming mode on `mm_action_output` (`mm_action_stream_init`) so writes flush chunks synchronously through `emit` using a small caller-supplied scratch buffer (e.g. 128–256 B), never building whole replies on the stack.
- Enforce an optional `max_bytes` ceiling so single-frame `@micro ` replies stay strictly within `MM_SESSION_FRAME_MAX` (4096 B) without constructing `cJSON` reply trees.
- Add a streaming Pipe read callback (`read_stream` receiving `mm_json *` and remaining frame budget) on `mm_session_pipe` alongside the existing `cJSON` callback for backward compatibility, and emit `catalog`, `actions`, `complete`, `action`, `write` and error frames via `mm_json`.

### 2. Caller-controlled memory placement (`mm_allocator`) and published budgets

Introduce a portable `mm_allocator` (`alloc`, `realloc`, `free`, `ctx`; `NULL` defaults to libc) plus ESP-IDF convenience helpers (`mm_esp_psram_allocator`, `mm_esp_internal_allocator`):

- Thread `mm_allocator` through `mm_journal` (single-volume, directory and multi-medium), buffered ring storage, and custody stores so callers place large structs, ring buffers, route tables and workspaces in PSRAM.
- Replace the 4 KiB static internal-DRAM `request` buffer in `ports/esp-idf/session_gatt.c` with caller-provided or allocator-placed storage, and allow caller-configured task stack size/placement.
- Eliminate whole-segment RAM caching on multi-medium reads (streaming sequential reads directly from segment files using a 24-byte cursor per medium).
- Publish measured internal DRAM, PSRAM and task stack budgets per API in `docs/memory-budgets.md`, explicitly noting that ESP32-S3 tasks writing SPI flash/NVS/LittleFS must keep their task stack in internal DRAM.

### 3. Multi-medium segment journal (`mm_journal_open_multi`)

Keep `MMJV` single-file volumes (`mm_journal_open_volume`) for small fixed-budget streams (such as radar health) and add a multi-medium segment-directory backend behind the same `mm_journal` handle so `mm_peer_batch`, `mm_send_window`, `mm_peer_confirm` and `mm_pipe` work unchanged:

- **Ordered media:** Primary (e.g. SD FAT) and fallback (e.g. LittleFS flash) segment directories using `<first_seq_16hex>.mms` Wire segments, with per-medium segment size limits (e.g. 1 MiB SD, 256 KiB flash) and free-space retirement (below a configurable percentage, e.g. 25%) emitting `MM_KIND_LOSS` (`MM_LOSS_EVICTED`).
- **Failover and CID hold-off:** After `failover_threshold` consecutive flush failures (default 3) on the primary medium, persist its opaque 64-bit medium ID (SD CID) as held-off via a caller persistence hook (NVS on ESP-IDF, file/callback on host), record `primary_through` so reads past that sequence skip the failing card (avoiding 1 s SD timeouts), and switch writes to the fallback medium. On boot or remount, matching ID holds off writes while preserving reads; a different ID clears the mark; `mm_journal_trust_primary` clears it explicitly.
- **Hot-swap:** `mm_journal_eject_primary` flushes, shifts writes to fallback without marking the card bad, reports unacked sequences still on the primary medium, and unmounts when drained or forced. `mm_journal_mount_primary` remounts under the hold-off rule and resumes primary writes if healthy.
- **Unified multi-medium reading and skipped-seq accounting:** Reads return the lowest sequence `>= from` across all readable media using per-medium file cursors (zero segment cache). If `from` is absent on all readable media and an expected medium is missing or errored, hold back skipping for `skip_waits` consecutive attempts (default 3) at the same `from`; once skipped, accumulate `skipped_seqs`, report the skipped range, and (for v1 streams) materialize an explicit `MM_LOSS_EVICTED` record so the receiver's contiguous `prefix` advances cleanly past the gap.
- **Sequence floor continuity:** Persist the next-sequence floor across flushes and expose `mm_journal_raise_floor(j, floor)`. When the floor jumps above the open segment's next sequence, start a new segment (preserving consecutive sequences within each segment so `mm_segment_scan` never mistakes a floor jump for a torn tail).

### 4. Buffered write path with a declared loss window (`mm_buffered_journal`)

Layer a lock-free SPSC ring (`mm_ring`, C11 atomics, caller-placed in PSRAM, e.g. 1 MiB) in front of `mm_journal`:

- Producers call non-blocking `mm_buffered_append()` from acquisition tasks (~335 B/s sustained). On ring overflow, increment a missed counter and emit `MM_LOSS_MISSED` once space returns. As of `v0.3.2`, `MM_LOSS_MISSED` emission is gated via `mm_buffered_options.missed_loss` (default `MM_BUFFERED_LOSS_INHERIT`, inheriting `mm_multi_options.emit_gap_loss` on multi-medium journals and emitting on single-medium journals).
- `mm_buffered_flush()` drains whole contiguous-sequence spans to the active segment, calls `fsync`, updates the persisted sequence floor, and advances the ring read index **only after durable commit**—preserving buffered records across SD write failure and failover to flash.
- A declared flush period (e.g. 30 s) and high-water trigger (e.g. 50% ring fill) define the power-loss window; callers drive `mm_buffered_flush()` from their own writer task (keeping control of core pinning, priority, WDT reset and PM CPU locks) or use an optional ESP-IDF FreeRTOS helper.

### 5. Relay custody over a BLE mesh (`mm_relay` + multi-origin custody store)

Extend [ADR 0005](0005-support-ble-custody-and-micropython.md) with a transport-agnostic **relay-initiated pull-drain protocol** alongside the existing GATT push service:

- **Pull-drain state machine (`micromeerschaum/relay.h`):** A relay (BLE Central) connects to an orphan (BLE Peripheral), performs mutual HMAC-SHA256 authentication (with a site/mesh key, or delegates to bonded BLE security), pulls v1 batches bounded to `max_batch_bytes` (e.g. 32 KiB over BLE, ≤ 56 KiB for LTE's 60 KiB request limit), and returns a binary `MMRC` receipt that the orphan verifies via `mm_peer_confirm`.
- **Two relay modes on one wire protocol:**
  - *Durable custody:* The relay commits each batch under the orphan's original `origin`, `generation` and `key` into a bounded multi-origin custody store (`mm_custody_store`), records the relay hop (`MM_TRANSPORT_BLE`, optional UTC `received_us`), issues a `MM_CUSTODY` receipt to release the orphan without holding BLE open across LTE, and later drains each custody stream to the destination via `mm_send_window` in ≤ 60 KiB batches.
  - *Volatile pass-through:* The relay forwards the batch directly to the destination and returns the destination's `MM_DESTINATION` receipt.
- **Transport adapters:** Provide an ESP-IDF NimBLE L2CAP CoC adapter (2048-byte SDUs, matching Walter's existing link budget) alongside the existing GATT adapter (`d9da0001-...`), and let `mm_peer_batch` accept an optional UTC clock callback for hop `received_us`. GATT remains a first-class fallback. Publish the exact internal-RAM cost of L2CAP CoC (NimBLE CoC mbuf pools, MTU/credits, task stack) in `docs/memory-budgets.md` and place buffers in PSRAM wherever NimBLE permits.

### 6. Standard Meerschaum 5.2.0 integration & server batch-receiver choice (Option C)

**Selected path — Option C (shared v1 receipt crate + upgraded `micro` receiver):**

- Export a reusable v1 prefix/loss/receipt state helper in the `micromeerschaum` Rust crate so `sra-ingest` can speak v1 binary `MMRC` receipts during transition without duplicating protocol rules, preserving `sra:ingest` tokens, dynamic `satellites/site_intervals` `may_relay`, and `plugin:sra-ingest/batches` / `cursors` for existing parser plugins (`sra-ld2450`, `sra-rs-lx432s`, `sra-mt5b9`) until a planned cutover.
- Upgrade the `micro` receiver plugin with configurable token scope, dynamic/rule-based grant policies (e.g. token-label == origin hex + relay authorization), initial cursor/floor seeding (so migrated counters seed from `plugin:sra-ingest/cursors` with zero re-upload storm and zero gap), and a raw-record read/replay bridge for binary sensor streams.

**Meerschaum 5.2.0 compatibility (checked against `~/Meerschaum` `release/5.2.0` / ADR 0013):**

- The native plugin C ABI (`mrsm_plugin_v1`, `mrsm_plugin_invoke_host_v1`) is unchanged and backwards-compatible with `meerschaum-plugin 5.1.7`. The new 5.2.0 transactional callbacks (`TX_SYNC_PIPE`, `TX_GET_PIPE_DATA`) are opt-in and not required by `micro`.
- Meerschaum 5.2.0's `LockOp::Flush` checks `[Lock::Sync, Lock::Clear, Lock::Drop]`. `micro:` device pipes already advertise `locks: ["clear", "drop", "delete", "parameters"]` (writable) or `["all"]` (read-only), so `mrsm flush pipes -i micro:...` is rejected cleanly without changes.
- `micro`'s replay worker (`pipe.sync` on keyed `upsert: true` pipes) is compatible with 5.2.0's non-destructive forward sync and in-place dtype evolution.

## Considered Options

### Server batch receiver: `micro` receiver vs `sra-ingest`

Heartbeats, OTA offers/downloads, token rotation, queued commands and core dumps are SRA fleet-control protocols and remain in `sra-ingest` under every option. The choice is which plugin handles `POST` batch ingestion for firmware 3's radar streams:

| Criterion | Option A: `micro` receiver takes over batches | Option B: `sra-ingest` speaks v1 `MMRC` receipts | Option C: Shared crate + `micro` receiver upgrades (Recommended) |
|---|---|---|---|
| **Authorization** | Requires adding dynamic grant policies to `micro` (token-label == origin hex + relay authorization hook/SQL query, configurable scope). | Reuses `sra:ingest` tokens and dynamic `satellites/site_intervals` `may_relay` immediately. | `micro` gains rule-based/dynamic grants & configurable scope; `sra-ingest` can also speak v1 during transition. |
| **Downstream parsers** | `sra-ld2450`, `sra-rs-lx432s`, `sra-mt5b9` must read from `micro`'s raw store or a raw-record replay output pipe instead of `plugin:sra-ingest/batches`. | Zero changes to existing parser plugins; continues writing `plugin:sra-ingest/batches` and `cursors`. | Allows SRA to switch firmware to v1 immediately (if desired) and migrate parsers on its own schedule. |
| **Seq continuity** | Needs initial cursor/floor seeding on `mm_stream` for migrated units, or a fresh v1 `generation` with parser migration. | Reads existing `plugin:sra-ingest/cursors` directly; zero re-upload storm, zero gap. | Both cursor seeding in `micro` and shared v1 receipt logic in `micromeerschaum` crate. |
| **Long-term maintenance** | Lowest: one v1 receiver for radar, radar health, and future sensors; true per-record dedup, route audit, and late-original replay. | Medium: SRA maintains a second batch endpoint (`sra-ingest` for radar, `micro` for radar health). | Lowest once cutover finishes, with lowest migration risk. |

### Multi-medium storage: extend `MMJV` vs segment directories

- **Rejected — extending `MMJV` single-file volumes to SD:** `MMJV` caps at 64 fixed slots (64 MiB max at 1 MiB/slot) and preallocates the full file up front (unsuitable for multi-GB SD retention and LittleFS 2× CoW provisioning overhead).
- **Chosen — multi-medium segment directories alongside `MMJV`:** Keeps `MMJV` for small fixed-budget streams (e.g. 25 KiB `radar_health`) and uses `.mms` segment directories for high-volume multi-medium streams, preserving `mm_dump` inspectability and zero-cache streaming reads.

### BLE mesh transport: GATT-only vs transport-agnostic pull-drain (+ L2CAP CoC)

- **Rejected — GATT push only:** Requires the low-power orphan to initiate connections as Central and suffers ~5–10× lower throughput (~8–16 KiB/s vs ~50–100 KiB/s on L2CAP CoC), keeping radios awake longer during backlog drains.
- **Chosen — transport-agnostic pull-drain with L2CAP CoC and GATT adapters:** Keeps custody protocol portable across transports and MicroPython while meeting Walter's power and throughput targets.

## Consequences

- **Supersedes the boundary in ADR 0003** for buffered and multi-medium streams while preserving single-medium `MMJV` and POSIX directory journals unchanged for existing callers.
- **Additive v0.3.0 C API:** Existing v0.2.1 headers and behavior remain source-compatible; new APIs (`json.h`, `alloc.h`, `mm_journal_open_multi`, `buffered.h`, `relay.h`) are opt-in.
- **Seq floor vs v1 contiguous prefix:** Skipping unreadable sequences or jumping `seq_floor` on a v1 stream must emit an explicit `MM_LOSS_EVICTED` declaration (or initialize the receiver stream baseline) so the receiver's contiguous `prefix` never stalls behind the jump.
- **ESP32-S3 stack placement rule:** Caller-controlled allocators move large data buffers (rings, session frames, custody caches) to PSRAM, while tasks invoking ESP-IDF SPI-flash/LittleFS/NVS operations must keep their FreeRTOS task stacks in internal DRAM.
