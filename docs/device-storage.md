# Bounded device storage

Open one mounted volume file per Pipe and delivery obligation. ESP-IDF and host applications use the same group writer, segment scanner, sequence allocator, loss records and receipt logic. A file created on one can be reopened on the other. The directory-based POSIX journal remains available for existing stores. [Journal API](../core/include/micromeerschaum/journal.h) · [Directory journal](host-journal.md)

```c
const mm_volume_options storage = {
    .segments = 16, .segment_bytes = 4096, .retention = MM_KEEP_OLD
};
mm_journal *journal;
mm_journal_status st = mm_journal_open_volume(&journal, "/store/PIPE.MM",
                                              &pipe_config, &storage, provision);
```

Set `provision` during commissioning of a fresh identity. Use `false` on routine boots. The caller supplies the origin, generation, exact Pipe key and receipt scope and gets a conflict if they differ from the stored values. Give a generation one allocator. When its sequence authority is lost, provision a new generation. A damaged or incomplete file requires recovery or explicit reprovisioning. Use one canonical pathname per image, including letter case on FAT, and serialize calls on the handle. The device port excludes a second owner of that path. [Stream generations](adr/0006-identify-stream-generations.md)

A received batch stores its authenticated sender and reported hops in the existing pair of manifest pages. The 2040-byte route area holds 81 direct ranges, or fewer ranges with longer paths. Each interval uses 25 bytes plus 17 per reported hop. Adjacent ranges on an identical path coalesce. Replaying an already observed path consumes no additional space. A full route area returns `FULL` and withholds the receipt. A relay retains this audit across payload reclamation. The first route write upgrades the manifest checksum to cover the entire 4096-byte page in the existing image. This version opens previous images and begins recording routes on new arrivals. Keep an upgraded image with a route-aware reader.

## Capacity and retention

`segments` selects 2–64 active slots. An extra slot stages an incoming group while the current groups stay readable. `segment_bytes` includes the segment header, key, record headers and payloads. Its range is 512 bytes to 1 MiB. File size is 8192 bytes plus `(segments + 1) * round_up(segment_bytes, 512)`. The default geometry uses 77,824 bytes. Readers cache at most one segment. Group encoding can require another segment-sized buffer. Smaller groups reduce acquisition memory. `max_bytes` in the Pipe config can impose a smaller runtime limit on active segment bytes. Firmware owns the filesystem mount, free space and card replacement.

* **Keep old** protects previously committed observations. On a full volume an origin checkpoints the number of rejected data samples in its existing metadata pages, returns `FULL` and assigns no sequences. `mm_journal_missed` reports the pending count. After a receipt, `mm_journal_reclaim` removes eligible segments and emits a typed missed-count record if space allows. `mm_journal_flush_loss` also attempts this directly. The metadata update publishing that record clears the counter. A second submission represents another acquisition attempt.
* **Keep new** packs the submitted group and, when required, one 56-byte framed eviction declaration into the spare slot. Choose group sizes with that space reserved. The journal replaces the minimum whole prefix of segments that makes room. The declaration covers unconfirmed sequence numbers from the confirmed position plus one through the last evicted sequence. It can subsume earlier declarations about that prefix. A checked metadata update publishes the evidence and retires the prefix together. Unconfirmed missed-count evidence stays protected. If retaining it prevents an eviction, the fallback counts the new observations as missed.
* **Receiving and custody** use finite capacity in both configurations. Ingest refuses new data when it cannot fit. Identical retries use already committed records. The origin's keep-new policy is never applied to a receiver's copy of someone else's stream.

A sender encountering an evicted prefix sends its retained declaration first so even a one-record batch can advance the receiver's cumulative receipt. `mm_journal_delivery_start` selects that declaration. `mm_journal_next` iterates physically retained sequence numbers. [Tiny-batch and retention tests](../core/tests/test_volume.c)

## What a successful commit checks

The `MMJV` v1 image uses two checksummed 2048-byte metadata pages at offsets 0 and 4096. Each names the active slots, their ranges and sizes, stream state, receipt position, pending loss count, geometry and epoch. Slots beginning at offset 8192 contain complete wire-format segments. A group write checks every byte written to its spare slot and calls `fsync`. It publishes a higher epoch in the alternate page, checks a second `fsync`, then mirrors the committed page and checks the final `fsync`. Normal commits create no new filesystem names. Receipt and counter changes only update the metadata copies.

Recovery selects a valid newest epoch, validates every selected segment and restores identity, range coverage and next sequence. It repairs a missing or older page from the validated copy. Both invalid pages, corrupted active records, overlapping runs or an unexplained origin gap stop recovery. A failed checkpoint leaves the handle uncertain until closed and reopened. Reconcile the incoming group at the returned candidate sequence. When only overflow accounting was attempted, the candidate is zero. Recheck the recovered missed count before retrying. Repeat an uncertain network ingest with the same original bytes.

The FAT VFS in ESP-IDF 5.5.6 propagates `f_sync` errors. Its SDMMC disk layer returns success for `CTRL_SYNC` and relies on the card write path. A card can have controller-specific power-loss behavior. The LittleFS 1.23.3 VFS propagates errors from file synchronization. LittleFS copy-on-write and garbage collection require headroom beyond the allocated image and can amplify writes. An I/O failure while recording loss is returned to the caller. A checked filesystem call alone cannot establish physical power-cut durability for a card or flash assembly. Physical cuts, stalls, wear and commit latency remain board qualification items. [ESP-IDF FatFs VFS](https://github.com/espressif/esp-idf/blob/v5.5.6/components/fatfs/vfs/vfs_fat.c) · [SDMMC disk operations](https://github.com/espressif/esp-idf/blob/v5.5.6/components/fatfs/diskio/diskio_sdmmc.c) · [LittleFS VFS](https://github.com/joltwallet/esp_littlefs/blob/v1.23.3/src/esp_littlefs.c)

## Multi-medium stats, streaming reads and loss-record gating

Multi-medium `.mms` journals (`mm_journal_open_multi`) and buffered journals (`mm_buffered_journal`) avoid per-call directory scans and provide explicit controls over synthesized binary v1 **Loss records**. [Journal API](../core/include/micromeerschaum/journal.h) · [Buffered journal API](../core/include/micromeerschaum/buffered.h) · [Memory budgets](memory-budgets.md)

* **O(1) stats vs explicit usage scans:** `mm_journal_multi_stats()` reads in-memory per-medium counters with **0** filesystem calls (`opendir`, `stat`, `fopen`) and reports `next_seq`, `high`, `confirmed`, `active_medium`, `primary_failures`, `write_errors`, `retired_segments`, `skipped_seqs`, `segment_count`, and `oldest_seq` (leaving `segment_bytes = 0`). Call `mm_journal_multi_usage(journal, medium_index, &usage)` only when an explicit `opendir`/`readdir` + `stat()` byte-usage report is needed for a mounted medium.
* **Streaming reads (`mm_journal_reader`):** Initialize a caller-owned, zero-heap `mm_journal_reader` (`72 B`) with `mm_journal_reader_init()`, read consecutive **Sequence numbers** with `mm_journal_reader_read()`, and release the underlying `FILE *` with `mm_journal_reader_close()`. The reader holds one segment file open across sequential reads, transitions transparently across segment rollovers and primary-to-fallback failover boundaries, and preserves `MM_JOURNAL_TOO_SMALL`, `MM_JOURNAL_NOT_FOUND`, and `MM_JOURNAL_UNCERTAIN` semantics. `mm_peer_batch()` and `mm_send_window()` use `mm_journal_reader` automatically.
* **Bulk cold-seek scanning and cooperative yield callback (`yield_fn`):** Cold segment seeks (such as finding `acked + 1` after a reboot when the in-memory read cursor is empty) and boot/reclaim segment scans parse consecutive record headers from a bounded `4 KiB` buffer stored in `mm_multi` (allocated via `mm_multi_options.allocator`, adding `0 B` to task stacks) instead of issuing per-record `fread` + `fseek` calls. To prevent long scans on flash filesystems (for example LittleFS on an ESP32-S3) from starving lower-priority RTOS tasks or tripping a task watchdog, register an optional `mm_yield_fn yield_fn` and `void *yield_ctx` on `mm_multi_options` (both default to `NULL`, disabled). When configured, any loop that walks records or segment files (cold seeks, `mm_journal_next()`, `mm_journal_delivery_start()`, boot/reclaim CRC scans, segment retirement, and `mm_journal_multi_usage()`) guarantees at most `MM_MULTI_YIELD_RECORDS` (`64`) records or directory entries walked and at most `MM_MULTI_YIELD_BYTES` (`16 KiB`) read via `fread` between callbacks: refills and large record-tail copies yield before any `<= 4 KiB` chunk read that would cross `16 KiB` (large `fseek` skips also account their skipped bytes on return). **Concurrency contract:** `yield_fn` runs mid-operation while `scan_buf` and the read cursor are live, so it must not re-enter the same `mm_journal` handle and any external mutex serializing that handle must remain held across `yield_fn` (unlike `mm_send_window()`'s `exchange` callback in [sender.h](../core/include/micromeerschaum/sender.h), where releasing the journal mutex across network I/O is permitted). The ESP-IDF port does not install a yield callback by default; wire it in firmware when opening the journal:

```c
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void journal_yield(void *ctx)
{
    (void)ctx;
    (void)esp_task_wdt_reset(); /* If the calling task is subscribed to TWDT. */
    vTaskDelay(1);              /* Or taskYIELD() when peers share the same priority. */
}

mm_multi_options opt = {
    /* ... media, meta, allocator ... */
    .yield_fn = journal_yield,
    .yield_ctx = NULL,
};
```
* **Synthesized binary v1 loss records:** A journal stack can synthesize two `MM_KIND_LOSS` record kinds on the wire:

| Loss kind | Trigger | Control option | Behavior when suppressed |
| --- | --- | --- | --- |
| `MM_LOSS_EVICTED` | Multi-medium oldest-segment retirement (`retire_oldest`) or unreadable-medium skip gaps | `mm_multi_options.emit_gap_loss` | Retires/skips segments and increments `retired_segments` / `skipped_seqs` without emitting a binary `MM_LOSS_EVICTED` record. |
| `MM_LOSS_MISSED` | Volatile ring overflow in `mm_buffered_append()` once ring space returns | `mm_buffered_options.missed_loss` (`MM_BUFFERED_LOSS_INHERIT = 0`, `MM_BUFFERED_LOSS_EMIT`, `MM_BUFFERED_LOSS_SUPPRESS`) | Always counts drops in `mm_buffered_stats.ring_drops` and returns `MM_JOURNAL_FULL`, without synthesizing a binary `MM_LOSS_MISSED` record. |

With the zero-initialized default `MM_BUFFERED_LOSS_INHERIT`, a buffered journal over a multi-medium store mirrors `mm_multi_options.emit_gap_loss`—so setting `emit_gap_loss = false` suppresses **both** `MM_LOSS_EVICTED` and `MM_LOSS_MISSED` wire records for receivers that do not yet decode binary v1 loss payloads. On directory and `MMJV` volume journals, `MM_BUFFERED_LOSS_INHERIT` preserves `MM_LOSS_MISSED` emission unless explicitly set to `MM_BUFFERED_LOSS_SUPPRESS`.
* **Single-owner sequence allocation, probe-driven eviction markers, and non-monotonic write guard:** While an `mm_buffered_journal` owns a multi-medium journal, the buffered journal is the sole owner of sequence number allocation (`mm_buffered_open()` returns `MM_JOURNAL_BUSY` if a second buffered owner tries to attach, and direct `mm_journal_append()` / `mm_journal_append_group()` return `MM_JOURNAL_BUSY` until `mm_buffered_close()`). Neither segment retirement (`retire_oldest`) nor delivery gap probing (`mm_journal_delivery_start()` / `mm_peer_batch()`) writes an `MM_LOSS_EVICTED` record directly at `next_seq` behind the producer's back:
  * Under a buffered owner, pending eviction ranges are computed as a pure function of delivery probes rather than queued at retirement or derived at open: `mm_journal_delivery_start()` probes all readable media (respecting `skip_waits` holdback), verifies that any cached `MM_LOSS_EVICTED` marker is still readable (dropping it and falling through if ejected or reclaimed), and if `from` is unreadable below `lowest` publishes the exact unreadable range `[from, lowest - 1]` into one volatile request slot (no-op if the same range is already published) and returns `MM_JOURNAL_BUSY` (counting `skipped_seqs` once per gap on `MM_JOURNAL_OK`, never on `BUSY` or repeated `OK` retries). The slot clears when a committed marker covers the requested range as narrowed (an earlier readable marker that already covers it counts, so flush writes no duplicate), when narrowing finds the whole range readable again, when a later probe reads a seq inside the range, when the confirmed cursor passes the range, or when the primary medium is remounted. Before reserving an idle seq or before the first commit attempt of a staged ring marker, flush narrows the marker's range once using the per-medium segment index (O(segments) file opens, not one per seq). Once a seq is reserved or staged, the sequence floor only ever increases and every retry commits byte-identical bytes; if a remount makes every seq in that range readable again between reservation/staging and commit, the v1 wire format has no zero-loss filler record, so that seq is still committed to keep seqs contiguous while the remounted records remain readable and deliver normally.
  * **Delivery contract (`BUSY`, flush, retry once):** When `mm_journal_delivery_start()`, `mm_peer_batch()`, or `mm_send_window()` returns `MM_JOURNAL_BUSY` under a buffered owner, call `mm_buffered_flush()` and retry once. Active producers materialize the requested `MM_LOSS_EVICTED` at `producer_next_seq` before the next appended record (mirroring `MM_LOSS_MISSED`); when the ring is empty (at entry or after draining queued data) and the producer is idle, `mm_buffered_flush()` reserves a sequence via the atomic sequence floor (never spinning and never leaving a reserved sequence unwritten) and commits the marker directly. Neither marker path counts in `appended_records`, so a caller that needs the seq of its own record reads `mm_buffered_stats.producer_next_seq` (one past the producer's last pushed record) on the producer thread right after `mm_buffered_append()`. `BUSY` also covers an SD hold-back retry, where a flush has nothing to commit; `mm_multi_stats.eviction_requested` is true only while a marker request waits for that flush.
  * `mm_multi.meta` stays v1 (44 bytes) with no new `mm_meta_store` keys, and `mm_multi_open()` never CRC-scans cold segments (only the newest segment per mounted medium). After a reboot, the first delivery probe re-derives any missing `[from, lowest - 1]` range on demand.
  * Without a buffered owner, `mm_multi` keeps direct unbuffered `MM_LOSS_EVICTED` emission during retirement and delivery start probes (including verifying cached marker readability before returning it).
  * `mm_multi` refuses any write run with `first_seq <= high` with `MM_JOURNAL_CONFLICT` before opening or truncating any segment file, and `mm_buffered_flush()` surfaces that error (incrementing `flush_errors` without consuming ring bytes) rather than silently overwriting committed records.

## Run the storage example

Use ESP-IDF 5.5.6 and an ESP32-S3. The example builds both the SDMMC and LittleFS mount paths. Select one in menuconfig, configure the SD clock, command and data GPIOs to match board wiring, and provide the required SD pull-ups. For on-board flash, provision a LittleFS filesystem in the `storage` partition. Disable `CONFIG_LITTLEFS_USE_ONLY_HASH` to enable file status queries. Both mount paths preserve existing files on mount failure. Enable initial provisioning in the Storage example menu for a fresh demo stream. The example uses fixed demonstration identity values.

```sh
cd examples/esp-idf/storage
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
```

The app appends two records, closes and reopens the image, then checks the final record. A second boot with the same image should print `Recovered group 3..4` after the first boot printed `Recovered group 1..2`. ESP-IDF 5.5.6 cross-built both LittleFS and SDMMC configurations for ESP32-S3. Under Espressif QEMU, successive boots recovered groups 1–2 and 3–4 from the same LittleFS image. The LittleFS path can be exercised under Espressif QEMU by merging a preformatted LittleFS image at offset 0x110000 into a fresh 4 MiB emulator flash image, then booting that file twice. Keep the same writable emulator flash between boots. The host suite also injects failed barriers during eviction, damages one manifest copy, fills custody storage and resumes delivery one record at a time. [Example](../examples/esp-idf/storage/main/storage.c) · [Host test](../core/tests/test_volume.c)
