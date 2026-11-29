// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/json.h"
#include "utf8.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static bool fail(mm_json *w)
{
    if (w) w->failed = true;
    return false;
}

static bool emit_raw(mm_json *w, const char *s, size_t n)
{
    if (!w || w->failed || !w->out) return fail(w);
    if (w->max_bytes && (n > w->max_bytes || w->written > w->max_bytes - n))
        return fail(w);
    if (n && !mm_action_write(w->out, s, n)) return fail(w);
    w->written += n;
    return true;
}

static bool emit_ch(mm_json *w, char c)
{
    return emit_raw(w, &c, 1u);
}

static bool in_object(const mm_json *w)
{
    return w->depth > 0 && ((w->container_mask >> (w->depth - 1u)) & 1u) != 0u;
}

static bool before_value(mm_json *w)
{
    if (!w || w->failed || w->in_raw_string) return fail(w);
    if (w->depth == 0) {
        if (w->root_done) return fail(w);
        return true;
    }
    if (in_object(w)) {
        if (!w->expect_value) return fail(w);
        w->expect_value = false;
        return true;
    }
    uint32_t bit = 1u << (w->depth - 1u);
    if (w->non_empty_mask & bit) {
        if (!emit_ch(w, ',')) return false;
    } else {
        w->non_empty_mask |= bit;
    }
    return true;
}

static void after_value(mm_json *w)
{
    if (w->depth == 0) w->root_done = true;
}

static bool emit_escaped(mm_json *w, const char *s, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    if (len && !s) return fail(w);
    if (!mm_utf8_valid((const uint8_t *)s, len)) return fail(w);
    size_t run = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        const char *esc = NULL;
        char ubuf[6];
        size_t elen = 0;
        if (c == '"') { esc = "\\\""; elen = 2u; }
        else if (c == '\\') { esc = "\\\\"; elen = 2u; }
        else if (c == '\b') { esc = "\\b"; elen = 2u; }
        else if (c == '\f') { esc = "\\f"; elen = 2u; }
        else if (c == '\n') { esc = "\\n"; elen = 2u; }
        else if (c == '\r') { esc = "\\r"; elen = 2u; }
        else if (c == '\t') { esc = "\\t"; elen = 2u; }
        else if (c < 0x20u) {
            ubuf[0] = '\\'; ubuf[1] = 'u'; ubuf[2] = '0'; ubuf[3] = '0';
            ubuf[4] = hex[(c >> 4) & 0x0fu];
            ubuf[5] = hex[c & 0x0fu];
            esc = ubuf;
            elen = 6u;
        }
        if (esc) {
            if (i > run && !emit_raw(w, s + run, i - run)) return false;
            if (!emit_raw(w, esc, elen)) return false;
            run = i + 1u;
        }
    }
    if (len > run && !emit_raw(w, s + run, len - run)) return false;
    return true;
}

void mm_json_init(mm_json *w, mm_action_output *out, size_t max_bytes)
{
    if (!w) return;
    *w = (mm_json){.out = out, .max_bytes = max_bytes};
    if (!out) w->failed = true;
}

bool mm_json_object_begin(mm_json *w)
{
    if (!before_value(w)) return false;
    if (w->depth >= MM_JSON_MAX_DEPTH) return fail(w);
    if (!emit_ch(w, '{')) return false;
    uint32_t bit = 1u << w->depth;
    w->container_mask |= bit;
    w->non_empty_mask &= ~bit;
    w->depth++;
    return true;
}

bool mm_json_object_end(mm_json *w)
{
    if (!w || w->failed || w->in_raw_string || !in_object(w) || w->expect_value)
        return fail(w);
    if (!emit_ch(w, '}')) return false;
    w->depth--;
    after_value(w);
    return true;
}

bool mm_json_array_begin(mm_json *w)
{
    if (!before_value(w)) return false;
    if (w->depth >= MM_JSON_MAX_DEPTH) return fail(w);
    if (!emit_ch(w, '[')) return false;
    uint32_t bit = 1u << w->depth;
    w->container_mask &= ~bit;
    w->non_empty_mask &= ~bit;
    w->depth++;
    return true;
}

bool mm_json_array_end(mm_json *w)
{
    if (!w || w->failed || w->in_raw_string || w->depth == 0 || in_object(w))
        return fail(w);
    if (!emit_ch(w, ']')) return false;
    w->depth--;
    after_value(w);
    return true;
}

bool mm_json_key_n(mm_json *w, const char *key, size_t len)
{
    if (!w || w->failed || w->in_raw_string || !in_object(w) || w->expect_value)
        return fail(w);
    if (len && !key) return fail(w);
    uint32_t bit = 1u << (w->depth - 1u);
    if (w->non_empty_mask & bit) {
        if (!emit_ch(w, ',')) return false;
    } else {
        w->non_empty_mask |= bit;
    }
    if (!emit_ch(w, '"') || !emit_escaped(w, key, len) || !emit_raw(w, "\":", 2u))
        return false;
    w->expect_value = true;
    return true;
}

bool mm_json_key(mm_json *w, const char *key)
{
    if (!key) return fail(w);
    return mm_json_key_n(w, key, strlen(key));
}

bool mm_json_null(mm_json *w)
{
    if (!before_value(w) || !emit_raw(w, "null", 4u)) return false;
    after_value(w);
    return true;
}

bool mm_json_bool(mm_json *w, bool value)
{
    if (!before_value(w)) return false;
    if (!emit_raw(w, value ? "true" : "false", value ? 4u : 5u)) return false;
    after_value(w);
    return true;
}

bool mm_json_int64(mm_json *w, int64_t value)
{
    if (!before_value(w)) return false;
    char buf[24];
    int n = snprintf(buf, sizeof buf, "%" PRId64, value);
    if (n <= 0 || (size_t)n >= sizeof buf || !emit_raw(w, buf, (size_t)n)) return false;
    after_value(w);
    return true;
}

bool mm_json_uint64(mm_json *w, uint64_t value)
{
    if (!before_value(w)) return false;
    char buf[24];
    int n = snprintf(buf, sizeof buf, "%" PRIu64, value);
    if (n <= 0 || (size_t)n >= sizeof buf || !emit_raw(w, buf, (size_t)n)) return false;
    after_value(w);
    return true;
}

bool mm_json_double(mm_json *w, double value)
{
    if (!before_value(w)) return false;
    if (!isfinite(value)) return fail(w);
    if (value == 0.0) value = 0.0; /* normalize -0.0 */
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%.17g", value);
    if (n <= 0 || (size_t)n >= sizeof buf || !emit_raw(w, buf, (size_t)n)) return false;
    after_value(w);
    return true;
}

bool mm_json_string_n(mm_json *w, const char *s, size_t len)
{
    if (!before_value(w)) return false;
    if (!emit_ch(w, '"') || !emit_escaped(w, s, len) || !emit_ch(w, '"')) return false;
    after_value(w);
    return true;
}

bool mm_json_string(mm_json *w, const char *s)
{
    if (!s) return fail(w);
    return mm_json_string_n(w, s, strlen(s));
}

bool mm_json_raw_string_begin(mm_json *w)
{
    if (!before_value(w) || !emit_ch(w, '"')) return false;
    w->in_raw_string = true;
    return true;
}

bool mm_json_raw_string_chunk(mm_json *w, const char *s, size_t len)
{
    if (!w || w->failed || !w->in_raw_string) return fail(w);
    return emit_escaped(w, s, len);
}

bool mm_json_raw_string_end(mm_json *w)
{
    if (!w || w->failed || !w->in_raw_string) return fail(w);
    w->in_raw_string = false;
    if (!emit_ch(w, '"')) return false;
    after_value(w);
    return true;
}

bool mm_json_time_us(mm_json *w, int64_t timestamp_us)
{
    return mm_json_object_begin(w) &&
           mm_json_key_n(w, "$us", 3u) &&
           mm_json_int64(w, timestamp_us) &&
           mm_json_object_end(w);
}

bool mm_json_value(mm_json *w, const mm_value *value)
{
    if (!value) return fail(w);
    switch (value->type) {
    case MM_VALUE_NULL: return mm_json_null(w);
    case MM_VALUE_BOOL: return mm_json_bool(w, value->as.boolean);
    case MM_VALUE_INT: return mm_json_int64(w, value->as.integer);
    case MM_VALUE_FLOAT: return mm_json_double(w, value->as.real);
    case MM_VALUE_TEXT: return mm_json_string_n(w, value->as.text.data, value->as.text.len);
    case MM_VALUE_TIME: return mm_json_time_us(w, value->as.timestamp_us);
    }
    return fail(w);
}

bool mm_json_row(mm_json *w, const mm_row *row)
{
    if (!row || (!row->fields && row->count)) return fail(w);
    if (!mm_json_object_begin(w)) return false;
    for (size_t i = 0; i < row->count; i++) {
        const mm_field *f = &row->fields[i];
        if (!f->name.len || !f->name.data) return fail(w);
        if (!mm_json_key_n(w, f->name.data, f->name.len) || !mm_json_value(w, &f->value))
            return false;
    }
    return mm_json_object_end(w);
}

bool mm_json_finish(mm_json *w)
{
    if (!w || w->failed || w->depth != 0 || w->expect_value || w->in_raw_string || !w->root_done)
        return fail(w);
    if (w->out->stream && !mm_action_flush(w->out)) return fail(w);
    return true;
}

size_t mm_json_remaining(const mm_json *w)
{
    if (!w || w->failed) return 0u;
    if (!w->max_bytes) return SIZE_MAX;
    return w->written <= w->max_bytes ? w->max_bytes - w->written : 0u;
}
