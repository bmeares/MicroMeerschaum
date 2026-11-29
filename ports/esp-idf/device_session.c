// SPDX-License-Identifier: Apache-2.0
#include "micromeerschaum/device_session.h"
#include "../../core/src/utf8.h"
#include "micromeerschaum/document.h"
#include "cJSON.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define PREFIX_LEN (sizeof MM_SESSION_PREFIX - 1u)
#define MEMBER(obj, key) cJSON_GetObjectItemCaseSensitive((obj), (key))

static bool text_key(const char *s)
{
    if (!s || !*s || !mm_utf8_valid((const uint8_t *)s, strlen(s))) return false;
    for (; *s; s++) if ((unsigned char)*s < 32 || *s == 127) return false;
    return true;
}

bool mm_device_session_init(mm_device_session *s, const mm_device_session_config *c)
{
    if (!s) return false;
    s->config = NULL;
    mm_device_session_reset(s);
    if (!c || !c->view.registry || c->view.local || (!c->pipes && c->pipe_count) ||
        (c->mode != MM_ACTION_QUOTED && c->mode != MM_ACTION_LITERAL && c->mode != MM_ACTION_LITERAL_PREFIX)) return false;
    for (size_t i = 0; i < c->pipe_count; i++) {
        const mm_session_pipe *p = &c->pipes[i];
        if (p->id <= 0 || (p->filters & ~7u) || !text_key(p->connector) || !text_key(p->metric) ||
            (p->location && !text_key(p->location)) || !text_key(p->instance)) return false;
        for (size_t j = 0; j < i; j++) {
            const mm_session_pipe *q = &c->pipes[j];
            if (p->id == q->id || (!strcmp(p->connector, q->connector) &&
                !strcmp(p->metric, q->metric) && !strcmp(p->location ? p->location : "",
                                                          q->location ? q->location : ""))) return false;
        }
    }
    s->config = c;
    return true;
}

void mm_device_session_reset(mm_device_session *s)
{
    if (s) { s->used = 0; s->discard = false; }
}

static bool digit(char c) { return c >= '0' && c <= '9'; }

static bool number_end(const char *s, size_t n, size_t *at, bool *precise)
{
    size_t i = *at;
    if (s[i] == '-') i++;
    if (i == n || !digit(s[i])) return false;
    size_t first = i;
    if (s[i++] == '0' && i < n && digit(s[i])) return false;
    while (i < n && digit(s[i])) i++;
    bool integer = true;
    if (i < n && s[i] == '.') {
        integer = false;
        if (++i == n || !digit(s[i])) return false;
        while (i < n && digit(s[i])) i++;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        integer = false;
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (i == n || !digit(s[i])) return false;
        while (i < n && digit(s[i])) i++;
    }
    /* cJSON uses doubles for numbers. Never round a decimal integer before a write. */
    if (integer && (i - first > 16 || (i - first == 16 && memcmp(s + first, "9007199254740991", 16) > 0)))
        *precise = false;
    if (i < n && !strchr(" \t\r,]}", s[i])) return false;
    *at = i - 1;
    return true;
}

/* cJSON owns structural and Unicode escape decoding. Check the parts of
 * RFC 8259 it accepts more loosely before allocating or entering a handler. */
static bool wire_json(const char *s, size_t n, bool *precise)
{
    if (!mm_utf8_valid((const uint8_t *)s, n)) return false;
    bool string = false;
    unsigned depth = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if ((unsigned char)c < 32 && (string || (c != '\t' && c != '\r'))) return false;
        if (c == '"') string = !string;
        else if (string && c == '\\') {
            if (++i == n || !strchr("\"\\/bfnrtu", s[i]) || !s[i]) return false;
            if (s[i] == 'u') {
                if (n - i < 5 || !memcmp(s + i + 1, "0000", 4)) return false;
                for (size_t j = 1; j <= 4; j++) {
                    char h = s[i + j];
                    if (!digit(h) && !(h >= 'A' && h <= 'F') && !(h >= 'a' && h <= 'f')) return false;
                }
                i += 4;
            }
        } else if (!string) {
            if (c == '{' || c == '[') { if (++depth > 8) return false; }
            else if (c == '}' || c == ']') { if (!depth) return false; depth--; }
            else if (c == '-' || digit(c)) { if (!number_end(s, n, &i, precise)) return false; }
            else if (!strchr(" \t\r:,truefalsn", c)) return false;
        }
    }
    return !string && !depth;
}

static bool unambiguous(const cJSON *j)
{
    if (cJSON_IsNumber(j) && !isfinite(j->valuedouble)) return false;
    for (const cJSON *v = j->child; v; v = v->next) {
        if (v->string) {
            for (const cJSON *other = v->next; other; other = other->next)
                if (!strcmp(v->string, other->string)) return false;
        }
        if (!unambiguous(v)) return false;
    }
    return true;
}

static bool valid_id(const char *id)
{
    if (!id || !*id || strlen(id) > 32) return false;
    for (; *id; id++)
        if (!digit(*id) && !(*id >= 'A' && *id <= 'Z') && !(*id >= 'a' && *id <= 'z')) return false;
    return true;
}

static bool integer(const cJSON *v, int max, int *out)
{
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= 0 && v->valuedouble <= max) ||
        (double)(int)v->valuedouble != v->valuedouble) return false;
    *out = (int)v->valuedouble;
    return true;
}

static bool scalar(const cJSON *v)
{
    if (cJSON_IsNull(v) || cJSON_IsBool(v) || cJSON_IsString(v)) return true;
    if (cJSON_IsNumber(v)) return isfinite(v->valuedouble);
    if (!cJSON_IsObject(v) || !v->child || v->child->next || strcmp(v->child->string, "$us")) return false;
    const cJSON *num = v->child;
    return cJSON_IsNumber(num) && fabs(num->valuedouble) <= 9007199254740991.0 &&
           trunc(num->valuedouble) == num->valuedouble;
}

static bool document(const cJSON *row)
{
    if (!cJSON_IsObject(row) || cJSON_GetArraySize(row) > (int)MM_DOCUMENT_MAX_FIELDS) return false;
    for (const cJSON *v = row->child; v; v = v->next)
        if (!*v->string || !scalar(v)) return false;
    return true;
}

static bool rows_valid(const cJSON *rows, int limit)
{
    if (!cJSON_IsArray(rows)) return false;
    for (const cJSON *row = rows->child; row; row = row->next)
        if (limit-- <= 0 || !document(row)) return false;
    return true;
}

static bool allowed(const mm_device_session_config *c, const mm_session_pipe *p, mm_session_access op)
{
    return c->allow_pipe && c->allow_pipe(p, op, c->user);
}

static bool fail(mm_action_output *out, const char *s)
{
    mm_action_puts(out, s);
    return false;
}

/* Begin a single-frame reply directly in s->reply using mm_json (zero cJSON
 * reply-tree heap allocations). Reserves 1 byte for the trailing LF. */
static bool reply_begin(mm_device_session *s, mm_action_output *frame_out, mm_json *j,
                        const char *id, bool ok)
{
    mm_action_output_init(frame_out, s->reply, sizeof s->reply);
    if (!mm_action_write(frame_out, MM_SESSION_PREFIX, PREFIX_LEN)) return false;
    mm_json_init(j, frame_out, MM_SESSION_FRAME_MAX - PREFIX_LEN - 1u);
    return mm_json_object_begin(j) &&
           mm_json_key(j, "v") && mm_json_int64(j, 1) &&
           mm_json_key(j, "id") && mm_json_string(j, id) &&
           mm_json_key(j, "ok") && mm_json_bool(j, ok) &&
           mm_json_key(j, ok ? "data" : "error");
}

static size_t reply_finish(mm_action_output *frame_out, mm_json *j)
{
    if (!mm_json_object_end(j) || !mm_json_finish(j)) return 0;
    if (frame_out->len >= MM_SESSION_FRAME_MAX) return 0;
    frame_out->data[frame_out->len++] = '\n';
    frame_out->data[frame_out->len] = '\0';
    return frame_out->len;
}

static bool emit_cjson_scalar(mm_json *j, const cJSON *v)
{
    if (cJSON_IsNull(v)) return mm_json_null(j);
    if (cJSON_IsBool(v)) return mm_json_bool(j, cJSON_IsTrue(v));
    if (cJSON_IsString(v)) return mm_json_string(j, v->valuestring);
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (!isfinite(d)) return false;
        if (fabs(d) <= 9007199254740991.0 && trunc(d) == d)
            return mm_json_int64(j, (int64_t)d);
        return mm_json_double(j, d);
    }
    if (cJSON_IsObject(v) && v->child && !v->child->next && !strcmp(v->child->string, "$us"))
        return mm_json_time_us(j, (int64_t)v->child->valuedouble);
    return false;
}

static bool emit_cjson_rows(mm_json *j, const cJSON *rows)
{
    if (!mm_json_array_begin(j)) return false;
    for (const cJSON *row = rows->child; row; row = row->next) {
        if (!mm_json_object_begin(j)) return false;
        for (const cJSON *v = row->child; v; v = v->next) {
            if (!mm_json_key(j, v->string) || !emit_cjson_scalar(j, v)) return false;
        }
        if (!mm_json_object_end(j)) return false;
    }
    return mm_json_array_end(j);
}

static bool emit_catalog_item(mm_json *j, const mm_device_session_config *c, const mm_session_pipe *p)
{
    bool can_read = (p->read_stream || p->read) && c->allow_op("read", c->user) && allowed(c, p, MM_SESSION_READ);
    bool can_write = p->write && c->allow_op("write", c->user) && allowed(c, p, MM_SESSION_WRITE);
    if (!mm_json_object_begin(j) ||
        !mm_json_key(j, "id") || !mm_json_int64(j, p->id) ||
        !mm_json_key(j, "key") || !mm_json_array_begin(j) ||
        !mm_json_string(j, p->connector) || !mm_json_string(j, p->metric) ||
        !(p->location ? mm_json_string(j, p->location) : mm_json_null(j)) ||
        !mm_json_array_end(j) ||
        !mm_json_key(j, "instance") || !mm_json_string(j, p->instance) ||
        !mm_json_key(j, "read") || !mm_json_bool(j, can_read) ||
        !mm_json_key(j, "write") || !mm_json_bool(j, can_write) ||
        !mm_json_key(j, "filters") || !mm_json_array_begin(j))
        return false;
    if ((p->filters & MM_SESSION_FILTER_BEGIN) && !mm_json_string(j, "begin")) return false;
    if ((p->filters & MM_SESSION_FILTER_END) && !mm_json_string(j, "end")) return false;
    if ((p->filters & MM_SESSION_FILTER_PARAMS) && !mm_json_string(j, "params")) return false;
    return mm_json_array_end(j) && mm_json_object_end(j);
}

static bool catalog(mm_device_session *s, const cJSON *request, const char *id,
                    mm_action_output *frame_out, mm_json *j, mm_action_output *err)
{
    int offset = 0, limit = 16;
    const cJSON *off = MEMBER(request, "offset"), *lim = MEMBER(request, "limit");
    if ((off && !integer(off, INT_MAX, &offset)) || (lim && !integer(lim, 64, &limit)))
        return fail(err, "Invalid catalog page.");
    if (!reply_begin(s, frame_out, j, id, true) ||
        !mm_json_object_begin(j) || !mm_json_key(j, "items") || !mm_json_array_begin(j))
        return fail(err, "Reply exceeds budget or unavailable.");
    /* Reserve exact closing trailer bytes: ],"more":false}} = 16 bytes (15 for true). */
    const size_t trailer = 16u;
    int count = 0;
    bool more = false;
    const mm_device_session_config *c = s->config;
    for (size_t i = 0; i < c->pipe_count; i++) {
        const mm_session_pipe *p = &c->pipes[i];
        if (!allowed(c, p, MM_SESSION_DISCOVER)) continue;
        if (offset) { offset--; continue; }
        if (count == limit) { more = true; break; }
        /* Snapshot buffer length and JSON state so an entry that exceeds the
         * frame budget can be cleanly rolled back to set more=true. */
        size_t saved_len = frame_out->len;
        mm_json saved_j = *j;
        bool ok = emit_catalog_item(j, c, p) && mm_json_remaining(j) >= trailer;
        if (!ok) {
            frame_out->len = saved_len;
            frame_out->data[saved_len] = '\0';
            frame_out->truncated = false;
            frame_out->failed = false;
            *j = saved_j;
            if (!count) return fail(err, "Catalog entry exceeds frame limit.");
            more = true;
            break;
        }
        count++;
    }
    return mm_json_array_end(j) &&
           mm_json_key(j, "more") && mm_json_bool(j, more) &&
           mm_json_object_end(j);
}

typedef struct {
    const mm_actions *registry;
    mm_json *j;
    bool ok;
} action_list;

static void list_name(const char *name, void *ctx)
{
    action_list *l = ctx;
    if (!l->ok) return;
    l->ok = mm_json_string(l->j, name);
}

static void list_action(const mm_action *a, void *ctx) { list_name(a->name, ctx); }

static void list_canonical(const char *name, void *ctx)
{
    action_list *l = ctx;
    for (size_t i = 0; i < l->registry->count; i++) {
        if (name == l->registry->slots[i]->name) { list_name(name, ctx); return; }
    }
}

/* Stream callback for actions invoked via @micro: writes action text directly
 * into an open JSON string in s->reply with zero intermediate DOM allocation. */
static bool stream_action_to_json(const char *bytes, size_t len, void *ctx)
{
    mm_json *j = ctx;
    if (memchr(bytes, 0, len)) return false;
    return mm_json_raw_string_chunk(j, bytes, len);
}

static bool named_actions(mm_device_session *s, const char *op, const cJSON *request,
                          const char *id, mm_action_output *frame_out, mm_json *j,
                          mm_action_output *err)
{
    const mm_action_view *v = &s->config->view;
    const char *line = cJSON_GetStringValue(MEMBER(request, "line"));
    if (strcmp(op, "actions") && !line) return fail(err, "Expected an action line.");
    if (!strcmp(op, "action")) {
        /* Stream action output straight into s->reply's JSON string; if the
         * action fails, mm_device_session_line resets s->reply and emits error. */
        if (!reply_begin(s, frame_out, j, id, true) || !mm_json_raw_string_begin(j))
            return fail(err, "Reply exceeds budget or unavailable.");
        mm_action_output action_out;
        char scratch[128];
        mm_action_stream_init(&action_out, scratch, sizeof scratch, stream_action_to_json, j);
        bool ok = mm_actions_dispatch(v, line, strlen(line), s->config->mode, &s->work, &action_out);
        if (!ok) {
            /* Action failed: capture any flushed/buffered message into err. */
            if (action_out.len && !action_out.failed)
                mm_action_write(err, action_out.data, action_out.len);
            return false;
        }
        if (!mm_action_flush(&action_out) || action_out.truncated || action_out.failed ||
            !mm_json_raw_string_end(j))
            return fail(err, "Reply exceeds budget or unavailable.");
        return true;
    }
    if (!reply_begin(s, frame_out, j, id, true) || !mm_json_array_begin(j))
        return fail(err, "Reply exceeds budget or unavailable.");
    action_list l = {v->registry, j, true};
    if (!strcmp(op, "actions")) mm_actions_visit(v, list_action, &l);
    else mm_actions_complete(v, line, strlen(line), list_canonical, &l);
    if (!l.ok || !mm_json_array_end(j)) return fail(err, "Action list exceeds frame limit.");
    return true;
}

static bool pipe_operation(mm_device_session *s, const cJSON *req, bool write,
                           const char *id, mm_action_output *frame_out, mm_json *j,
                           mm_action_output *err)
{
    const mm_device_session_config *c = s->config;
    const cJSON *key = MEMBER(req, "key");
    if (!cJSON_IsArray(key) || cJSON_GetArraySize(key) != 3) return fail(err, "Invalid Pipe key.");
    const char *connector = cJSON_GetStringValue(key->child), *metric = cJSON_GetStringValue(key->child->next);
    const cJSON *loc = key->child->next->next;
    const char *location = cJSON_GetStringValue(loc);
    if (!text_key(connector) || !text_key(metric) || (!cJSON_IsNull(loc) && !text_key(location)))
        return fail(err, "Invalid Pipe key.");
    const mm_session_pipe *p = NULL;
    for (size_t i = 0; i < c->pipe_count; i++) {
        const mm_session_pipe *candidate = &c->pipes[i];
        if (!strcmp(candidate->connector, connector) && !strcmp(candidate->metric, metric) &&
            !strcmp(candidate->location ? candidate->location : "", location ? location : "")) {
            p = candidate;
            break;
        }
    }
    if (!p || !allowed(c, p, MM_SESSION_DISCOVER) ||
        !allowed(c, p, write ? MM_SESSION_WRITE : MM_SESSION_READ) ||
        (write ? !p->write : (!p->read_stream && !p->read)))
        return fail(err, "Pipe unavailable.");
    if (write) {
        const cJSON *rows = MEMBER(req, "rows");
        if (!rows_valid(rows, 128)) return fail(err, "Invalid write rows.");
        if (!p->write(rows, err, p->user)) return false;
        if (err->truncated || err->failed || memchr(err->data, 0, err->len) ||
            !mm_utf8_valid((const uint8_t *)err->data, err->len))
            return fail(err, "Reply unavailable after execution.");
        return reply_begin(s, frame_out, j, id, true) && mm_json_string_n(j, err->data, err->len);
    }
    int limit;
    const cJSON *begin = MEMBER(req, "begin"), *end = MEMBER(req, "end"), *params = MEMBER(req, "params");
    if (!integer(MEMBER(req, "limit"), 128, &limit) ||
        (begin && !scalar(begin)) || (end && !scalar(end)) || (params && !cJSON_IsNull(params) && !cJSON_IsObject(params)))
        return fail(err, "Invalid read selection.");
    if ((begin && !cJSON_IsNull(begin) && !(p->filters & MM_SESSION_FILTER_BEGIN)) ||
        (end && !cJSON_IsNull(end) && !(p->filters & MM_SESSION_FILTER_END)) ||
        (params && params->child && !(p->filters & MM_SESSION_FILTER_PARAMS)))
        return fail(err, "Unsupported read selection.");
    for (const cJSON *param = params ? params->child : NULL; param; param = param->next) {
        if (!*param->string) return fail(err, "Invalid read parameters.");
        if (cJSON_IsArray(param)) {
            for (const cJSON *arg = param->child; arg; arg = arg->next)
                if (!scalar(arg)) return fail(err, "Invalid read parameters.");
        } else if (!scalar(param)) return fail(err, "Invalid read parameters.");
    }
    if (p->read_stream) {
        if (!reply_begin(s, frame_out, j, id, true) || !mm_json_array_begin(j))
            return fail(err, "Reply exceeds budget or unavailable.");
        if (!p->read_stream(req, j, err, p->user)) return false;
        return mm_json_array_end(j);
    }
    cJSON *rows = cJSON_CreateArray();
    if (!rows) return fail(err, "Out of memory.");
    bool ok = p->read(req, rows, err, p->user);
    if (ok && !rows_valid(rows, limit)) ok = fail(err, "Read exceeded requested document bounds.");
    if (ok) ok = reply_begin(s, frame_out, j, id, true) && emit_cjson_rows(j, rows);
    cJSON_Delete(rows);
    return ok;
}

static bool fields(const cJSON *req, const char *const *extra)
{
    for (const cJSON *v = req->child; v; v = v->next) {
        if (!strcmp(v->string, "v") || !strcmp(v->string, "id") || !strcmp(v->string, "op")) continue;
        size_t i = 0;
        while (extra[i] && strcmp(v->string, extra[i])) i++;
        if (!extra[i]) return false;
    }
    return true;
}

static bool execute(mm_device_session *s, const cJSON *req, const char *id, bool precise,
                    mm_action_output *frame_out, mm_json *j, mm_action_output *err)
{
    static const char *const page[] = {"offset", "limit", NULL}, *const line[] = {"line", NULL};
    static const char *const read[] = {"key", "limit", "begin", "end", "params", NULL};
    static const char *const write[] = {"key", "rows", NULL}, *const empty[] = {NULL};
    const char *op = cJSON_GetStringValue(MEMBER(req, "op"));
    int version;
    if (!precise || !unambiguous(req) || !integer(MEMBER(req, "v"), 1, &version) || version != 1 || !op)
        return fail(err, "Invalid or unsupported request.");
    const mm_device_session_config *c = s->config;
    if (!c->allow_op || !c->allow_op(op, c->user)) return fail(err, "Operation unavailable.");
    if (!strcmp(op, "catalog") && fields(req, page)) return catalog(s, req, id, frame_out, j, err);
    if ((!strcmp(op, "actions") && fields(req, empty)) ||
        ((!strcmp(op, "action") || !strcmp(op, "complete")) && fields(req, line)))
        return named_actions(s, op, req, id, frame_out, j, err);
    if (!strcmp(op, "read") && fields(req, read)) return pipe_operation(s, req, false, id, frame_out, j, err);
    if (!strcmp(op, "write") && fields(req, write)) return pipe_operation(s, req, true, id, frame_out, j, err);
    return fail(err, "Unknown operation or fields.");
}

bool mm_device_session_line(mm_device_session *s, const char *line, size_t n, mm_action_emit_fn emit, void *io)
{
    if (!s || !s->config || !line || !emit) return false;
    if (n > MM_SESSION_FRAME_MAX || n <= PREFIX_LEN || line[n - 1] != '\n' ||
        memcmp(line, MM_SESSION_PREFIX, PREFIX_LEN)) return true;
    const char *json = line + PREFIX_LEN, *end;
    size_t size = n - PREFIX_LEN - 1u;
    bool precise = true;
    if (!wire_json(json, size, &precise)) return true;
    cJSON *req = cJSON_ParseWithLengthOpts(json, size, &end, false);
    if (!req) return true;
    while (end < json + size && (*end == ' ' || *end == '\t' || *end == '\r')) end++;
    const char *id = cJSON_GetStringValue(MEMBER(req, "id"));
    if (end != json + size || !cJSON_IsObject(req) || !valid_id(id)) { cJSON_Delete(req); return true; }

    mm_action_output err, frame_out;
    mm_action_output_init(&err, s->line, sizeof s->line);
    mm_json j;
    mm_json_init(&j, NULL, 0);
    bool ok = execute(s, req, id, precise, &frame_out, &j, &err);
    size_t used = ok ? reply_finish(&frame_out, &j) : 0;
    if (!used) {
        const char *msg = "Operation failed.";
        if (!ok && !err.truncated && !err.failed && err.len &&
            !memchr(err.data, 0, err.len) && mm_utf8_valid((const uint8_t *)err.data, err.len)) {
            msg = err.data;
        } else if (ok) {
            msg = "Reply exceeds budget or unavailable.";
        }
        if (reply_begin(s, &frame_out, &j, id, false) && mm_json_string(&j, msg))
            used = reply_finish(&frame_out, &j);
    }
    if (!used) {
        int length = snprintf(s->reply, sizeof s->reply,
            MM_SESSION_PREFIX "{\"v\":1,\"id\":\"%s\",\"ok\":false,\"error\":\"Reply exceeds budget or unavailable.\"}\n", id);
        used = (size_t)length;
    }
    cJSON_Delete(req);
    return emit(s->reply, used, io);
}

bool mm_device_session_feed(mm_device_session *s, const char *p, size_t n, mm_action_emit_fn emit, void *io)
{
    if (!s || !s->config || (!p && n) || !emit) return false;
    for (size_t i = 0; i < n; i++) {
        if (s->used == MM_SESSION_FRAME_MAX) s->discard = true;
        if (!s->discard) s->line[s->used++] = p[i];
        if (p[i] != '\n') continue;
        bool accepted = s->discard || mm_device_session_line(s, s->line, s->used, emit, io);
        mm_device_session_reset(s);
        if (!accepted) return false;
    }
    return true;
}
