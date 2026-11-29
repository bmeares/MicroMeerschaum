// SPDX-License-Identifier: Apache-2.0
#ifndef MICROMEERSCHAUM_JSON_H
#define MICROMEERSCHAUM_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "micromeerschaum/actions.h"
#include "micromeerschaum/document.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MM_JSON_MAX_DEPTH 16u

/* Bounded, zero-heap streaming RFC 8259 JSON emitter.
 * Emits fragments directly through mm_action_output (either auto-flushing
 * stream mode or a bounded buffer) with fixed ~40 B state and zero DOM heap. */
typedef struct {
    mm_action_output *out;
    size_t written;
    size_t max_bytes;       /* 0 = unlimited */
    uint32_t container_mask;/* bit d: 1 = object, 0 = array */
    uint32_t non_empty_mask;/* bit d: 1 = has at least one item */
    uint8_t depth;
    bool expect_value;
    bool root_done;
    bool in_raw_string;
    bool failed;
    bool overflowed;
} mm_json;

/* Snapshot of a buffered mm_json writer and its mm_action_output cursor.
 * Valid only for buffered sinks (out->stream == false); supports nesting. */
typedef struct {
    const mm_json *owner;
    size_t written;
    size_t out_len;
    uint32_t container_mask;
    uint32_t non_empty_mask;
    uint8_t depth;
    bool expect_value;
    bool root_done;
    bool in_raw_string;
    bool out_truncated;
    bool out_failed;
} mm_json_checkpoint;

void mm_json_init(mm_json *w, mm_action_output *out, size_t max_bytes);

/* Save/restore/commit speculative writes on a buffered mm_json writer.
 * save() returns false without poisoning w if w is failed or streaming.
 * commit() verifies balanced containers and checks remaining space against
 * automatic closing bytes (depth + open raw string) plus extra_reserve:
 * budget/buffer overflow rolls back cleanly and returns false; hard errors
 * (NaN, invalid UTF-8, nesting/API misuse, unbalanced containers) leave
 * w->failed set and return false. */
bool mm_json_checkpoint_save(const mm_json *w, mm_json_checkpoint *cp);
bool mm_json_checkpoint_rollback(mm_json *w, const mm_json_checkpoint *cp);
bool mm_json_checkpoint_commit(mm_json *w, const mm_json_checkpoint *cp, size_t extra_reserve);

bool mm_json_object_begin(mm_json *w);
bool mm_json_object_end(mm_json *w);
bool mm_json_array_begin(mm_json *w);
bool mm_json_array_end(mm_json *w);

bool mm_json_key(mm_json *w, const char *key);
bool mm_json_key_n(mm_json *w, const char *key, size_t len);

bool mm_json_null(mm_json *w);
bool mm_json_bool(mm_json *w, bool value);
bool mm_json_int64(mm_json *w, int64_t value);
bool mm_json_uint64(mm_json *w, uint64_t value);
bool mm_json_double(mm_json *w, double value);
bool mm_json_string(mm_json *w, const char *s);
bool mm_json_string_n(mm_json *w, const char *s, size_t len);

/* Stream an arbitrary text span into a JSON string value in chunks without
 * allocating or buffering the complete string. Each chunk must be valid UTF-8
 * (complete code points per chunk). */
bool mm_json_raw_string_begin(mm_json *w);
bool mm_json_raw_string_chunk(mm_json *w, const char *s, size_t len);
bool mm_json_raw_string_end(mm_json *w);

/* Device-session wire representation for typed UTC microseconds: {"$us":N}. */
bool mm_json_time_us(mm_json *w, int64_t timestamp_us);
bool mm_json_value(mm_json *w, const mm_value *value);
bool mm_json_row(mm_json *w, const mm_row *row);
bool mm_json_try_row(mm_json *w, const mm_row *row, size_t extra_reserve);

/* Verify balanced containers and flush output if in streaming mode. */
bool mm_json_finish(mm_json *w);

/* Bytes remaining before max_bytes, or SIZE_MAX if unbounded. */
size_t mm_json_remaining(const mm_json *w);

#ifdef __cplusplus
}
#endif
#endif
