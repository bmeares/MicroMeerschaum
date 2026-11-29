// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/alloc.h"
#include "micromeerschaum/json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; \
} } while (0)

typedef struct {
    char buf[8192];
    size_t len;
    size_t calls;
    size_t max_chunk;
    bool fail_after_enabled;
    size_t fail_after_bytes;
} collector;

static bool collect_emit(const char *data, size_t len, void *ctx)
{
    collector *c = ctx;
    if (c->fail_after_enabled && c->len + len > c->fail_after_bytes) return false;
    if (c->len + len >= sizeof c->buf) return false;
    memcpy(c->buf + c->len, data, len);
    c->len += len;
    c->buf[c->len] = '\0';
    c->calls++;
    if (len > c->max_chunk) c->max_chunk = len;
    return true;
}

static int test_streaming_tiny_scratch(void)
{
    collector c = {0};
    char scratch[16]; /* tiny 16-byte stack scratch buffer */
    mm_action_output out;
    mm_action_stream_init(&out, scratch, sizeof scratch, collect_emit, &c);
    mm_json j;
    mm_json_init(&j, &out, 0);

    CHECK(mm_json_object_begin(&j));
    CHECK(mm_json_key(&j, "unit") && mm_json_string(&j, "206ef1dcca28"));
    CHECK(mm_json_key(&j, "ok") && mm_json_bool(&j, true));
    CHECK(mm_json_key(&j, "count") && mm_json_int64(&j, -42));
    CHECK(mm_json_key(&j, "high") && mm_json_uint64(&j, UINT64_MAX));
    CHECK(mm_json_key(&j, "empty") && mm_json_null(&j));
    CHECK(mm_json_key(&j, "ts") && mm_json_time_us(&j, 1730000000123456LL));
    CHECK(mm_json_key(&j, "esc") && mm_json_string(&j, "a\"b\\c\nd\te\x01"));
    CHECK(mm_json_key(&j, "parts") && mm_json_array_begin(&j));
    for (int i = 0; i < 10; i++) {
        CHECK(mm_json_object_begin(&j));
        CHECK(mm_json_key(&j, "idx") && mm_json_int64(&j, i));
        CHECK(mm_json_key(&j, "v") && mm_json_double(&j, (double)i + 0.5));
        CHECK(mm_json_object_end(&j));
    }
    CHECK(mm_json_array_end(&j));
    CHECK(mm_json_object_end(&j));
    CHECK(mm_json_finish(&j));
    CHECK(c.calls > 10u); /* emitted incrementally in small fragments */
    CHECK(strstr(c.buf, "\"unit\":\"206ef1dcca28\"") != NULL);
    CHECK(strstr(c.buf, "\"high\":18446744073709551615") != NULL);
    CHECK(strstr(c.buf, "\"ts\":{\"$us\":1730000000123456}") != NULL);
    CHECK(strstr(c.buf, "\"esc\":\"a\\\"b\\\\c\\nd\\te\\u0001\"") != NULL);
    CHECK(strstr(c.buf, "\"idx\":9,\"v\":9.5") != NULL);
    CHECK(c.len == j.written);
    return 0;
}

static int test_raw_string_and_action_printf(void)
{
    collector c = {0};
    char scratch[32];
    mm_action_output out;
    mm_action_stream_init(&out, scratch, sizeof scratch, collect_emit, &c);
    mm_json j;
    mm_json_init(&j, &out, 0);

    CHECK(mm_json_object_begin(&j));
    CHECK(mm_json_key(&j, "data") && mm_json_raw_string_begin(&j));
    CHECK(mm_json_raw_string_chunk(&j, "line 1\n", 7u));
    CHECK(mm_json_raw_string_chunk(&j, "quote: \"ok\"\t", 12u));
    CHECK(mm_json_raw_string_end(&j));
    CHECK(mm_json_object_end(&j));
    CHECK(mm_json_finish(&j));
    CHECK(strcmp(c.buf, "{\"data\":\"line 1\\nquote: \\\"ok\\\"\\t\"}") == 0);

    /* Action streaming printf */
    memset(&c, 0, sizeof c);
    mm_action_stream_init(&out, scratch, sizeof scratch, collect_emit, &c);
    for (int i = 0; i < 8; i++) {
        CHECK(mm_action_printf(&out, "row=%d status=%s\n", i, "ok"));
    }
    CHECK(mm_action_flush(&out));
    CHECK(c.calls >= 4u);
    CHECK(strstr(c.buf, "row=0 status=ok\n") != NULL);
    CHECK(strstr(c.buf, "row=7 status=ok\n") != NULL);
    return 0;
}

static int test_budget_and_validation(void)
{
    char buf[64];
    mm_action_output out;
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json j;
    mm_json_init(&j, &out, 24u);
    CHECK(mm_json_object_begin(&j));
    CHECK(mm_json_key(&j, "k") && mm_json_string(&j, "short"));
    CHECK(mm_json_remaining(&j) == 24u - j.written);
    /* Exceeding budget fails cleanly. */
    CHECK(!mm_json_key(&j, "too_long_key_for_budget"));
    CHECK(j.failed);
    CHECK(!mm_json_finish(&j));

    /* Reject NaN, Infinity, invalid UTF-8, and excessive nesting. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 0);
    CHECK(!mm_json_double(&j, NAN));
    CHECK(j.failed);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 0);
    CHECK(!mm_json_string_n(&j, "\xff\xfe", 2u));
    CHECK(j.failed);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 0);
    for (unsigned d = 0; d < MM_JSON_MAX_DEPTH; d++) CHECK(mm_json_array_begin(&j));
    CHECK(!mm_json_array_begin(&j));
    CHECK(j.failed);

    /* mm_row emission */
    mm_field fields[] = {
        {{"sensor", 6u}, {.type = MM_VALUE_TEXT, .as.text = {"ld2450", 6u}}},
        {{"mv", 2u}, {.type = MM_VALUE_INT, .as.integer = 3912}},
        {{"ts", 2u}, {.type = MM_VALUE_TIME, .as.timestamp_us = 1000}},
        {{"on", 2u}, {.type = MM_VALUE_BOOL, .as.boolean = true}},
    };
    mm_row row = {fields, 4u};
    char rowbuf[256];
    mm_action_output_init(&out, rowbuf, sizeof rowbuf);
    mm_json_init(&j, &out, sizeof rowbuf - 1u);
    CHECK(mm_json_row(&j, &row));
    CHECK(mm_json_finish(&j));
    CHECK(strcmp(rowbuf, "{\"sensor\":\"ld2450\",\"mv\":3912,\"ts\":{\"$us\":1000},\"on\":true}") == 0);
    return 0;
}

typedef struct {
    size_t allocs;
    size_t frees;
    size_t bytes;
} alloc_counts;

static void *counting_alloc(void *ctx, size_t n)
{
    alloc_counts *c = ctx;
    c->allocs++;
    c->bytes += n;
    return malloc(n);
}

static void *counting_realloc(void *ctx, void *p, size_t n)
{
    alloc_counts *c = ctx;
    c->allocs++;
    c->bytes += n;
    return realloc(p, n);
}

static void counting_free(void *ctx, void *p)
{
    alloc_counts *c = ctx;
    c->frees++;
    free(p);
}

static int test_allocator(void)
{
    alloc_counts counts = {0};
    mm_allocator a = {counting_alloc, counting_realloc, counting_free, &counts};
    char *s = mm_strdup(&a, "psram-placed");
    CHECK(s && strcmp(s, "psram-placed") == 0 && counts.allocs == 1u);
    s = mm_realloc(&a, s, 64u);
    CHECK(s && counts.allocs == 2u);
    mm_free(&a, s);
    CHECK(counts.frees == 1u);

    uint8_t *z = mm_calloc(&a, 16u, 8u);
    CHECK(z != NULL);
    for (size_t i = 0; i < 128u; i++) CHECK(z[i] == 0u);
    mm_free(&a, z);
    CHECK(counts.frees == 2u);

    /* Ensure sizeof(mm_json) and sizeof(mm_json_checkpoint) remain tiny for embedded stacks. */
    CHECK(sizeof(mm_json) <= 64u);
    CHECK(sizeof(mm_json_checkpoint) <= 64u);
    return 0;
}

static int test_closing_byte_guard(void)
{
    char buf[64];
    mm_action_output out;
    mm_json j;

    /* Exact-fit empty object: "{}" needs 2 bytes; max_bytes=1 must overflow on '{'. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 1u);
    CHECK(!mm_json_object_begin(&j));
    CHECK(j.failed && j.overflowed);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 2u);
    CHECK(mm_json_object_begin(&j) && mm_json_object_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "{}") == 0);

    /* Nested object + array: {"a":[12]} is 10 bytes. With max_bytes=9, writing 12
     * must overflow so "]}" remains closable after rollback. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 10u);
    CHECK(mm_json_object_begin(&j) && mm_json_key(&j, "a") && mm_json_array_begin(&j));
    CHECK(mm_json_remaining(&j) == 10u - j.written);
    CHECK(mm_json_int64(&j, 12));
    CHECK(mm_json_array_end(&j) && mm_json_object_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "{\"a\":[12]}") == 0);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 9u);
    CHECK(mm_json_object_begin(&j) && mm_json_key(&j, "a") && mm_json_array_begin(&j));
    mm_json_checkpoint cp;
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(!mm_json_int64(&j, 12));
    CHECK(j.failed && j.overflowed);
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(!j.failed && !j.overflowed);
    CHECK(mm_json_array_end(&j) && mm_json_object_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "{\"a\":[]}") == 0);

    /* Raw string guard: {"s":"ab"} is 10 bytes (6 prefix + 2 payload + 2 closing). */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 10u);
    CHECK(mm_json_object_begin(&j) && mm_json_key(&j, "s") && mm_json_raw_string_begin(&j));
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(!mm_json_raw_string_chunk(&j, "abc", 3u));
    CHECK(j.failed && j.overflowed);
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(!j.failed && !j.overflowed);
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(mm_json_raw_string_chunk(&j, "ab", 2u));
    CHECK(mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(mm_json_raw_string_end(&j) && mm_json_object_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "{\"s\":\"ab\"}") == 0);

    /* Buffered capacity guard when max_bytes == 0 (10 usable bytes + NUL). */
    char small[11];
    mm_action_output_init(&out, small, sizeof small);
    mm_json_init(&j, &out, 0u);
    CHECK(mm_json_remaining(&j) == SIZE_MAX);
    CHECK(mm_json_object_begin(&j) && mm_json_key(&j, "a") && mm_json_array_begin(&j));
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(!mm_json_int64(&j, 123));
    CHECK(j.failed && j.overflowed && out.truncated);
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(!j.failed && !j.overflowed && !out.truncated);
    CHECK(mm_json_int64(&j, 12));
    CHECK(mm_json_array_end(&j) && mm_json_object_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(small, "{\"a\":[12]}") == 0);
    return 0;
}

static int test_checkpoints_and_try_row(void)
{
    char buf[128];
    mm_action_output out;
    mm_json j;
    mm_json_checkpoint cp;

    /* Bounded array rollback on overflow: [{"i":0},{"i":1},{"i":2}] is 25 bytes;
     * adding ,{"i":3} would be 33 bytes > 32. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 32u);
    CHECK(mm_json_array_begin(&j));
    int emitted = 0;
    for (int i = 0; i < 10; i++) {
        CHECK(mm_json_checkpoint_save(&j, &cp));
        (void)(mm_json_object_begin(&j) && mm_json_key(&j, "i") &&
               mm_json_int64(&j, i) && mm_json_object_end(&j));
        if (!mm_json_checkpoint_commit(&j, &cp, 0u)) {
            CHECK(!j.failed && !j.overflowed);
            break;
        }
        emitted++;
    }
    CHECK(emitted == 3);
    CHECK(mm_json_array_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "[{\"i\":0},{\"i\":1},{\"i\":2}]") == 0);

    /* extra_reserve enforcement: {"items":[{"i":0}],"more":true} is 31 bytes;
     * reserve 13 bytes for ,"more":false on top of depth 2 (2 bytes = ]}) -> 15 bytes.
     * Prefix {"items":[ is 10 bytes; item0 is 7 bytes (rem=14 < 15 with max=31,
     * rem=15 >= 15 with max=32). */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 32u);
    CHECK(mm_json_object_begin(&j) && mm_json_key(&j, "items") && mm_json_array_begin(&j));
    emitted = 0;
    for (int i = 0; i < 4; i++) {
        CHECK(mm_json_checkpoint_save(&j, &cp));
        (void)(mm_json_object_begin(&j) && mm_json_key(&j, "i") &&
               mm_json_int64(&j, i) && mm_json_object_end(&j));
        if (!mm_json_checkpoint_commit(&j, &cp, 13u)) {
            CHECK(!j.failed && !j.overflowed);
            break;
        }
        emitted++;
    }
    CHECK(emitted == 1);
    CHECK(mm_json_array_end(&j) && mm_json_key(&j, "more") &&
          mm_json_bool(&j, true) && mm_json_object_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "{\"items\":[{\"i\":0}],\"more\":true}") == 0);

    /* Explicit rollback restores comma/non-empty tracking for first and subsequent items. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, sizeof buf - 1u);
    CHECK(mm_json_array_begin(&j));
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(mm_json_int64(&j, 1));
    CHECK(mm_json_checkpoint_rollback(&j, &cp));
    CHECK(mm_json_int64(&j, 2));
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(mm_json_int64(&j, 3));
    CHECK(mm_json_checkpoint_rollback(&j, &cp));
    CHECK(mm_json_int64(&j, 4));
    CHECK(mm_json_array_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "[2,4]") == 0);

    /* Nested checkpoints: inner rollback leaves outer checkpoint intact. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 32u);
    CHECK(mm_json_array_begin(&j));
    mm_json_checkpoint outer, inner;
    CHECK(mm_json_checkpoint_save(&j, &outer));
    CHECK(mm_json_object_begin(&j));
    CHECK(mm_json_key(&j, "a") && mm_json_int64(&j, 1));
    CHECK(mm_json_checkpoint_save(&j, &inner));
    (void)(mm_json_key(&j, "overflow_field_name") && mm_json_string(&j, "too_long"));
    CHECK(!mm_json_checkpoint_commit(&j, &inner, 0u));
    CHECK(!j.failed);
    CHECK(mm_json_object_end(&j));
    CHECK(mm_json_checkpoint_commit(&j, &outer, 0u));
    CHECK(mm_json_array_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "[{\"a\":1}]") == 0);

    /* Streaming sink rejects checkpoint_save and try_row without poisoning writer. */
    collector c = {0};
    char scratch[16];
    mm_action_stream_init(&out, scratch, sizeof scratch, collect_emit, &c);
    mm_json_init(&j, &out, 0u);
    CHECK(mm_json_array_begin(&j));
    CHECK(!mm_json_checkpoint_save(&j, &cp));
    CHECK(!j.failed);
    mm_field sf = {{"k", 1u}, {.type = MM_VALUE_INT, .as.integer = 7}};
    mm_row srow = {&sf, 1u};
    CHECK(!mm_json_try_row(&j, &srow, 0u));
    CHECK(!j.failed);
    CHECK(mm_json_row(&j, &srow) && mm_json_array_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(c.buf, "[{\"k\":7}]") == 0);

    /* Mismatched owner checkpoint is rejected. */
    char buf2[64];
    mm_action_output out2;
    mm_json j2;
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 64u);
    mm_action_output_init(&out2, buf2, sizeof buf2);
    mm_json_init(&j2, &out2, 64u);
    CHECK(mm_json_checkpoint_save(&j, &cp));
    CHECK(!mm_json_checkpoint_rollback(&j2, &cp));
    CHECK(!j2.failed);
    CHECK(!mm_json_checkpoint_commit(&j2, &cp, 0u));
    CHECK(j2.failed && !j2.overflowed);
    /* save() on already-failed writer returns false. */
    mm_json_checkpoint cp2;
    CHECK(!mm_json_checkpoint_save(&j2, &cp2));

    /* Hard errors (NaN, invalid UTF-8, unbalanced depth, dangling key) stay failed. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 64u);
    CHECK(mm_json_array_begin(&j) && mm_json_checkpoint_save(&j, &cp));
    (void)(mm_json_object_begin(&j) && mm_json_key(&j, "x") &&
           mm_json_double(&j, NAN) && mm_json_object_end(&j));
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(j.failed && !j.overflowed);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 64u);
    CHECK(mm_json_array_begin(&j) && mm_json_checkpoint_save(&j, &cp));
    (void)(mm_json_object_begin(&j) && mm_json_key(&j, "s") &&
           mm_json_string_n(&j, "\xff\xfe", 2u) && mm_json_object_end(&j));
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(j.failed && !j.overflowed);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 64u);
    CHECK(mm_json_array_begin(&j) && mm_json_checkpoint_save(&j, &cp));
    CHECK(mm_json_object_begin(&j));
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(j.failed && !j.overflowed);

    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 64u);
    CHECK(mm_json_object_begin(&j) && mm_json_checkpoint_save(&j, &cp));
    CHECK(mm_json_key(&j, "dangling"));
    CHECK(!mm_json_checkpoint_commit(&j, &cp, 0u));
    CHECK(j.failed && !j.overflowed);

    /* mm_json_try_row: fills bounded array cleanly, then stops on overflow. */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 28u);
    CHECK(mm_json_array_begin(&j));
    emitted = 0;
    for (int i = 0; i < 5; i++) {
        mm_field f = {{"n", 1u}, {.type = MM_VALUE_INT, .as.integer = i}};
        mm_row r = {&f, 1u};
        if (!mm_json_try_row(&j, &r, 0u)) {
            CHECK(!j.failed);
            break;
        }
        emitted++;
    }
    CHECK(emitted == 3); /* [{"n":0},{"n":1},{"n":2}] = 25 bytes; next = 33 > 28 */
    CHECK(mm_json_array_end(&j) && mm_json_finish(&j));
    CHECK(strcmp(buf, "[{\"n\":0},{\"n\":1},{\"n\":2}]") == 0);

    /* mm_json_try_row preserves hard errors (NaN). */
    mm_action_output_init(&out, buf, sizeof buf);
    mm_json_init(&j, &out, 64u);
    CHECK(mm_json_array_begin(&j));
    mm_field bad_f = {{"n", 1u}, {.type = MM_VALUE_FLOAT, .as.real = NAN}};
    mm_row bad_r = {&bad_f, 1u};
    CHECK(!mm_json_try_row(&j, &bad_r, 0u));
    CHECK(j.failed && !j.overflowed);
    return 0;
}

int main(void)
{
    if (test_streaming_tiny_scratch()) return 1;
    if (test_raw_string_and_action_printf()) return 1;
    if (test_budget_and_validation()) return 1;
    if (test_allocator()) return 1;
    if (test_closing_byte_guard()) return 1;
    if (test_checkpoints_and_try_row()) return 1;
    return 0;
}
