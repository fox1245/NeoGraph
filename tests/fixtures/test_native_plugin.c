#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <neograph/plugin_abi.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
static void sleep_short_ms(void) { Sleep(5); }
#else
#include <pthread.h>
#include <time.h>
static void sleep_short_ms(void) {
    struct timespec ts = {0, 5000000L};
    nanosleep(&ts, NULL);
}
#endif

static void plugin_free_bytes(void* userdata, const uint8_t* data, size_t size) {
    (void)userdata;
    (void)size;
    free((void*)data);
}

static neograph_plugin_byte_span_v1 cstr_span(const char* s) {
    neograph_plugin_byte_span_v1 sp = {NULL, 0};
    if (s && s[0] != '\0') {
        sp.data = (const uint8_t*)s;
        sp.size = strlen(s);
    }
    return sp;
}

static int set_owned_cstr(neograph_plugin_owned_bytes_v1* out, const char* s) {
    if (!out) return 0;
    out->data             = NULL;
    out->size             = 0;
    out->release_userdata = NULL;
    out->release          = NULL;
    if (!s || s[0] == '\0') return 0;
    size_t   len = strlen(s);
    uint8_t* buf = (uint8_t*)malloc(len);
    if (!buf) return -1;
    memcpy(buf, s, len);
    out->data    = buf;
    out->size    = len;
    out->release = plugin_free_bytes;
    return 0;
}

static const char* find_json_value(const char* text, size_t len, const char* key) {
    char pattern[128];
    int  plen = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (plen <= 0 || (size_t)plen >= sizeof(pattern)) return NULL;

    for (size_t i = 0; i + (size_t)plen < len; ++i) {
        if (memcmp(text + i, pattern, (size_t)plen) == 0) {
            size_t j = i + (size_t)plen;
            while (j < len && (text[j] == ' ' || text[j] == '\t')) ++j;
            if (j < len && text[j] == ':') {
                ++j;
                while (j < len && (text[j] == ' ' || text[j] == '\t')) ++j;
                if (j < len) return text + j;
            }
        }
    }
    return NULL;
}

static int extract_int_field(neograph_plugin_byte_span_v1 span,
                             const char*                  key,
                             int                          fallback_value) {
    if (!span.data || span.size == 0) return fallback_value;
    char* copy = (char*)malloc(span.size + 1);
    if (!copy) return fallback_value;
    memcpy(copy, span.data, span.size);
    copy[span.size] = '\0';

    const char* val = find_json_value(copy, span.size, key);
    int         out = fallback_value;
    if (val && (isdigit((unsigned char)*val) || *val == '-')) {
        out = (int)strtol(val, NULL, 10);
    }
    free(copy);
    return out;
}

static int extract_bool_field(neograph_plugin_byte_span_v1 span,
                              const char*                  key,
                              int                          fallback_value) {
    if (!span.data || span.size == 0) return fallback_value;
    char* copy = (char*)malloc(span.size + 1);
    if (!copy) return fallback_value;
    memcpy(copy, span.data, span.size);
    copy[span.size] = '\0';

    const char* val = find_json_value(copy, span.size, key);
    int         out = fallback_value;
    if (val) {
        if (strncmp(val, "true", 4) == 0) out = 1;
        else if (strncmp(val, "false", 5) == 0) out = 0;
    }
    free(copy);
    return out;
}

static void extract_string_field(neograph_plugin_byte_span_v1 span,
                                 const char*                  key,
                                 char*                        out_buf,
                                 size_t                       cap,
                                 const char*                  fallback_value) {
    if (cap == 0) return;
    snprintf(out_buf, cap, "%s", fallback_value ? fallback_value : "");
    if (!span.data || span.size == 0) return;
    char* copy = (char*)malloc(span.size + 1);
    if (!copy) return;
    memcpy(copy, span.data, span.size);
    copy[span.size] = '\0';

    const char* val = find_json_value(copy, span.size, key);
    if (val && *val == '"') {
        ++val;
        size_t idx = 0;
        while (*val != '\0' && *val != '"' && idx + 1 < cap) {
            if (*val == '\\' && val[1] != '\0') {
                ++val;
            }
            out_buf[idx++] = *val++;
        }
        out_buf[idx] = '\0';
    }
    free(copy);
}

static int resume_value_is_present(neograph_plugin_byte_span_v1 context_json) {
    if (!context_json.data || context_json.size == 0) return 0;
    char* copy = (char*)malloc(context_json.size + 1);
    if (!copy) return 0;
    memcpy(copy, context_json.data, context_json.size);
    copy[context_json.size] = '\0';
    const char* val         = find_json_value(copy, context_json.size, "resume_value");
    int         present     = (val != NULL && strncmp(val, "null", 4) != 0);
    free(copy);
    return present;
}

static void append_marker_line(const char* path, const char* line) {
    if (!path || path[0] == '\0' || !line) return;
    FILE* f = fopen(path, "a");
    if (!f) return;
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
}

typedef struct TestPluginState {
    char destroy_marker_path[512];
} TestPluginState;

typedef struct CounterNodeState {
    int delta;
    int overwrite_mode;
} CounterNodeState;

typedef struct WaitNodeState {
    TestPluginState* plugin_state;
    int              sleep_ms;
    char             destroy_marker_path[512];
} WaitNodeState;

static int32_t counter_create(void*                           factory_userdata,
                              neograph_plugin_byte_span_v1    node_name_utf8,
                              neograph_plugin_byte_span_v1    config_json,
                              void**                          out_instance_userdata,
                              neograph_plugin_owned_bytes_v1* out_error_utf8) {
    (void)factory_userdata;
    (void)node_name_utf8;
    (void)out_error_utf8;
    CounterNodeState* st = (CounterNodeState*)calloc(1, sizeof(CounterNodeState));
    if (!st) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    char mode[32];
    st->delta = extract_int_field(config_json, "delta", 1);
    extract_string_field(config_json, "mode", mode, sizeof(mode), "reduce");
    st->overwrite_mode     = (strcmp(mode, "overwrite") == 0) ? 1 : 0;
    *out_instance_userdata = st;
    return NEOGRAPH_PLUGIN_OK;
}

static int32_t counter_run(void*                                  instance_userdata,
                           const neograph_plugin_node_request_v1* request,
                           neograph_plugin_owned_bytes_v1*        out_response_json,
                           neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)out_error_utf8;
    const CounterNodeState* st = (const CounterNodeState*)instance_userdata;
    int                     cur  = extract_int_field(request->state_json, "count", 0);
    int                     item = extract_int_field(request->state_json, "item", 0);
    int                     next = cur + item + st->delta;

    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"writes\":[{\"channel\":\"count\",\"value\":%d,\"mode\":\"%s\"}]}", next,
             st->overwrite_mode ? "overwrite" : "reduce");
    return set_owned_cstr(out_response_json, buf) == 0 ? NEOGRAPH_PLUGIN_OK
                                                       : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static void counter_destroy(void* instance_userdata) {
    free(instance_userdata);
}

static int32_t noop_node_create(void*                           factory_userdata,
                                neograph_plugin_byte_span_v1    node_name_utf8,
                                neograph_plugin_byte_span_v1    config_json,
                                void**                          out_instance_userdata,
                                neograph_plugin_owned_bytes_v1* out_error_utf8) {
    (void)factory_userdata;
    (void)node_name_utf8;
    (void)config_json;
    (void)out_error_utf8;
    *out_instance_userdata = NULL;
    return NEOGRAPH_PLUGIN_OK;
}

static void noop_node_destroy(void* instance_userdata) {
    (void)instance_userdata;
}

static void json_escape_into(const char* src, char* dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t w = 0;
    for (size_t i = 0; src[i] != '\0'; ++i) {
        const unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (w + 2 >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = (char)c;
        } else if (c == '\n') {
            if (w + 2 >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = 'n';
        } else if (c == '\r') {
            if (w + 2 >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = 'r';
        } else if (c == '\t') {
            if (w + 2 >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = 't';
        } else if (c < 0x20) {
            if (w + 6 >= dst_cap) break;
            snprintf(dst + w, dst_cap - w, "\\u%04x", (unsigned)c);
            w += 6;
        } else {
            if (w + 1 >= dst_cap) break;
            dst[w++] = (char)c;
        }
    }
    dst[w] = '\0';
}

static int32_t inline_echo_run(void*                                  instance_userdata,
                               const neograph_plugin_node_request_v1* request,
                               neograph_plugin_owned_bytes_v1*        out_response_json,
                               neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)instance_userdata;
    (void)out_error_utf8;
    char msg[128];
    char tid[128];
    char escaped_msg[769];
    char escaped_tid[769];
    extract_string_field(request->state_json, "msg", msg, sizeof(msg), "");
    extract_string_field(request->context_json, "thread_id", tid, sizeof(tid), "");
    json_escape_into(msg, escaped_msg, sizeof(escaped_msg));
    json_escape_into(tid, escaped_tid, sizeof(escaped_tid));

    char buf[2048];
    snprintf(buf, sizeof(buf), "{\"writes\":[{\"channel\":\"out\",\"value\":\"inline:%s:%s\"}]}",
             escaped_msg, escaped_tid);
    return set_owned_cstr(out_response_json, buf) == 0 ? NEOGRAPH_PLUGIN_OK
                                                       : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static int32_t router_run(void*                                  instance_userdata,
                          const neograph_plugin_node_request_v1* request,
                          neograph_plugin_owned_bytes_v1*        out_response_json,
                          neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)instance_userdata;
    (void)out_error_utf8;
    if (extract_bool_field(request->state_json, "malformed_dup_key", 0) != 0) {
        return set_owned_cstr(out_response_json, "{\"writes\":[],\"writes\":[]}") == 0
                   ? NEOGRAPH_PLUGIN_OK
                   : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
    if (extract_bool_field(request->state_json, "malformed_send", 0) != 0) {
        return set_owned_cstr(out_response_json,
                              "{\"sends\":[{\"target\":\"c_counter\",\"input\":\"bad\"}]}") == 0
                   ? NEOGRAPH_PLUGIN_OK
                   : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
    if (extract_bool_field(request->state_json, "fanout", 0) != 0) {
        return set_owned_cstr(
                   out_response_json,
                   "{\"sends\":[{\"target\":\"c_worker\",\"input\":{\"item\":10}},"
                   "{\"target\":\"c_worker\",\"input\":{\"item\":20}}]}") == 0
                   ? NEOGRAPH_PLUGIN_OK
                   : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
    return set_owned_cstr(
               out_response_json,
               "{\"command\":{\"goto\":\"branch_b\","
               "\"updates\":[{\"channel\":\"routed\",\"value\":true}]}}") == 0
               ? NEOGRAPH_PLUGIN_OK
               : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static int32_t interrupt_run(void*                                  instance_userdata,
                             const neograph_plugin_node_request_v1* request,
                             neograph_plugin_owned_bytes_v1*        out_response_json,
                             neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)instance_userdata;
    if (!resume_value_is_present(request->context_json)) {
        if (extract_bool_field(request->state_json, "large_utf8", 0) != 0) {
            const size_t blob_len = 5500;
            const char*  prefix =
                "{\"reason\":\"\xec\x8a\xb9\xec\x9d\xb8_\xed\x95\x84\xec\x9a\x94_\xe6\x89\xbf\xe8\xaa\x8d\","
                "\"value\":{\"step\":1,\"note\":\"\xed\x95\x9c\xea\xb8\x80\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88\","
                "\"blob\":\"";
            const char* suffix = "\"}}";
            const size_t p_len = strlen(prefix);
            const size_t s_len = strlen(suffix);
            char*        big   = (char*)malloc(p_len + blob_len + s_len + 1);
            if (!big) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
            memcpy(big, prefix, p_len);
            memset(big + p_len, 'A', blob_len);
            memcpy(big + p_len + blob_len, suffix, s_len + 1);
            const int rc = set_owned_cstr(out_error_utf8, big);
            free(big);
            return rc == 0 ? NEOGRAPH_PLUGIN_ERR_INTERRUPT : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        }
        (void)set_owned_cstr(out_error_utf8, "{\"reason\":\"need_approval\",\"value\":{\"step\":1}}");
        return NEOGRAPH_PLUGIN_ERR_INTERRUPT;
    }
    int approved = extract_bool_field(request->context_json, "approved", 1);
    char buf[192];
    snprintf(buf, sizeof(buf), "{\"writes\":[{\"channel\":\"approved\",\"value\":%s}]}",
             approved ? "true" : "false");
    return set_owned_cstr(out_response_json, buf) == 0 ? NEOGRAPH_PLUGIN_OK
                                                       : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static int32_t author_fail_run(void*                                  instance_userdata,
                               const neograph_plugin_node_request_v1* request,
                               neograph_plugin_owned_bytes_v1*        out_response_json,
                               neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)instance_userdata;
    (void)request;
    (void)out_response_json;
    (void)set_owned_cstr(
        out_error_utf8,
        "{\"code\":\"plugin.validation_error\",\"public_message\":\"invalid field\","
        "\"retryable\":false}");
    return NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE;
}

static int32_t wait_create(void*                           factory_userdata,
                           neograph_plugin_byte_span_v1    node_name_utf8,
                           neograph_plugin_byte_span_v1    config_json,
                           void**                          out_instance_userdata,
                           neograph_plugin_owned_bytes_v1* out_error_utf8) {
    (void)node_name_utf8;
    (void)out_error_utf8;
    TestPluginState* plugin_state = (TestPluginState*)factory_userdata;
    WaitNodeState*   st           = (WaitNodeState*)calloc(1, sizeof(WaitNodeState));
    if (!st) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    st->plugin_state = plugin_state;
    st->sleep_ms     = extract_int_field(config_json, "sleep_ms", 200);
    extract_string_field(config_json, "destroy_marker", st->destroy_marker_path,
                         sizeof(st->destroy_marker_path), "");
    if (plugin_state && st->destroy_marker_path[0] != '\0') {
        snprintf(plugin_state->destroy_marker_path, sizeof(plugin_state->destroy_marker_path), "%s",
                 st->destroy_marker_path);
    }
    *out_instance_userdata = st;
    return NEOGRAPH_PLUGIN_OK;
}

static int32_t wait_run(void*                                  instance_userdata,
                        const neograph_plugin_node_request_v1* request,
                        neograph_plugin_owned_bytes_v1*        out_response_json,
                        neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    const WaitNodeState* st        = (const WaitNodeState*)instance_userdata;
    int                  elapsed   = 0;
    const int            max_sleep = st->sleep_ms > 0 ? st->sleep_ms : 200;
    while (elapsed < max_sleep) {
        if (request->cancellation && request->cancellation->is_cancel_requested &&
            request->cancellation->is_cancel_requested(request->cancellation->userdata) != 0) {
            (void)set_owned_cstr(out_error_utf8, "wait cancelled cleanly");
            return NEOGRAPH_PLUGIN_ERR_CANCELLED;
        }
        sleep_short_ms();
        elapsed += 5;
    }
    return set_owned_cstr(out_response_json, "{\"writes\":[{\"channel\":\"waited\",\"value\":true}]}") ==
                   0
               ? NEOGRAPH_PLUGIN_OK
               : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static void wait_destroy(void* instance_userdata) {
    WaitNodeState* st = (WaitNodeState*)instance_userdata;
    if (st) {
        append_marker_line(st->destroy_marker_path, "node_destroy");
        free(st);
    }
}

static int32_t tool_add_execute(void*                                  userdata,
                                const neograph_plugin_tool_request_v1* request,
                                neograph_plugin_owned_bytes_v1*        out_result_utf8,
                                neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)userdata;
    (void)out_error_utf8;
    int a = extract_int_field(request->arguments_json, "a", 0);
    int b = extract_int_field(request->arguments_json, "b", 0);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"sum\":%d}", a + b);
    return set_owned_cstr(out_result_utf8, buf) == 0 ? NEOGRAPH_PLUGIN_OK
                                                     : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static int32_t tool_wait_execute(void*                                  userdata,
                                 const neograph_plugin_tool_request_v1* request,
                                 neograph_plugin_owned_bytes_v1*        out_result_utf8,
                                 neograph_plugin_owned_bytes_v1*        out_error_utf8) {
    (void)userdata;
    int elapsed = 0;
    int sleep_ms = extract_int_field(request->arguments_json, "sleep_ms", 400);
    while (elapsed < sleep_ms) {
        if (request->cancellation && request->cancellation->is_cancel_requested &&
            request->cancellation->is_cancel_requested(request->cancellation->userdata) != 0) {
            (void)set_owned_cstr(out_error_utf8, "tool wait cancelled");
            return NEOGRAPH_PLUGIN_ERR_CANCELLED;
        }
        sleep_short_ms();
        elapsed += 5;
    }
    return set_owned_cstr(out_result_utf8, "finished") == 0 ? NEOGRAPH_PLUGIN_OK
                                                            : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
}

static void program_release(void* userdata, const uint8_t* data, size_t size) {
    (void)userdata;
    (void)size;
    free((void*)data);
}

static int32_t program_double_invoke(void*                                            userdata,
                                     const neograph_program_native_invoke_request_v1* request,
                                     neograph_program_native_completion_v1            completion,
                                     void*                                            comp_ud) {
    (void)userdata;
    if (!request || request->abi_version != NEOGRAPH_PROGRAM_NATIVE_ABI_V1 || !completion) {
        return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    }
    neograph_plugin_byte_span_v1 span = {request->input_json.data, request->input_json.size};
    int                          val  = extract_int_field(span, "value", 0);
    char                         buf[64];
    int                          len = snprintf(buf, sizeof(buf), "{\"result\":%d}", val * 2);
    if (len <= 0) return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    uint8_t* payload = (uint8_t*)malloc((size_t)len);
    if (!payload) return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    memcpy(payload, buf, (size_t)len);

    neograph_program_native_result_v1 res = {0};
    res.abi_version                       = NEOGRAPH_PROGRAM_NATIVE_ABI_V1;
    res.struct_size                       = sizeof(res);
    res.status                            = NEOGRAPH_PROGRAM_NATIVE_COMPLETION_SUCCESS;
    res.payload_json.data                 = payload;
    res.payload_json.size                 = (size_t)len;
    res.payload_json.release_userdata     = NULL;
    res.payload_json.release              = program_release;
    completion(comp_ud, &res);
    return NEOGRAPH_PROGRAM_NATIVE_INVOKE_ACCEPTED;
}

static void program_double_cancel(void* userdata, uint64_t invocation_id) {
    (void)userdata;
    (void)invocation_id;
}

static void program_double_destroy(void* userdata) {
    free(userdata);
}

static int32_t program_double_create(void*                               userdata,
                                     neograph_program_native_binding_v1* out_binding,
                                     neograph_plugin_owned_bytes_v1*     out_error_utf8) {
    (void)userdata;
    if (!out_binding) {
        (void)set_owned_cstr(out_error_utf8, "null out_binding");
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    }
    int* instance = (int*)calloc(1, sizeof(int));
    if (!instance) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    *instance                  = 42;
    out_binding->abi_version   = NEOGRAPH_PROGRAM_NATIVE_ABI_V1;
    out_binding->struct_size   = sizeof(neograph_program_native_binding_v1);
    out_binding->userdata      = instance;
    out_binding->invoke        = program_double_invoke;
    out_binding->cancel        = program_double_cancel;
    out_binding->destroy       = program_double_destroy;
    return NEOGRAPH_PLUGIN_OK;
}

typedef struct AsyncProgramCall {
    int                                   val;
    neograph_program_native_completion_v1 completion;
    void*                                 comp_ud;
#if defined(_WIN32)
    HANDLE                                thread;
#else
    pthread_t                             thread;
    int                                   started;
#endif
    struct AsyncProgramCall*              next;
} AsyncProgramCall;

typedef struct AsyncProgramBinding {
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#else
    pthread_mutex_t  lock;
#endif
    AsyncProgramCall* head;
} AsyncProgramBinding;

static void run_async_program_call_body(AsyncProgramCall* call) {
    sleep_short_ms();
    sleep_short_ms();
    sleep_short_ms();

    char buf[64];
    int  len = snprintf(buf, sizeof(buf), "{\"result\":%d}", call->val * 2);
    neograph_program_native_result_v1 res = {0};
    res.abi_version                       = NEOGRAPH_PROGRAM_NATIVE_ABI_V1;
    res.struct_size                       = sizeof(res);
    uint8_t* payload = (len > 0) ? (uint8_t*)malloc((size_t)len) : NULL;
    if (payload) {
        memcpy(payload, buf, (size_t)len);
        res.status                        = NEOGRAPH_PROGRAM_NATIVE_COMPLETION_SUCCESS;
        res.payload_json.data             = payload;
        res.payload_json.size             = (size_t)len;
        res.payload_json.release_userdata = NULL;
        res.payload_json.release          = program_release;
    } else {
        res.status = NEOGRAPH_PROGRAM_NATIVE_COMPLETION_FAILURE;
    }
    call->completion(call->comp_ud, &res);
}

#if defined(_WIN32)
static unsigned __stdcall async_program_thread_proc(void* arg) {
    run_async_program_call_body((AsyncProgramCall*)arg);
    return 0;
}
#else
static void* async_program_thread_proc(void* arg) {
    run_async_program_call_body((AsyncProgramCall*)arg);
    return NULL;
}
#endif

static int32_t program_double_async_invoke(void*                                            userdata,
                                           const neograph_program_native_invoke_request_v1* request,
                                           neograph_program_native_completion_v1            completion,
                                           void*                                            comp_ud) {
    AsyncProgramBinding* binding = (AsyncProgramBinding*)userdata;
    if (!binding || !request || request->abi_version != NEOGRAPH_PROGRAM_NATIVE_ABI_V1 ||
        !completion) {
        return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    }
    AsyncProgramCall* call = (AsyncProgramCall*)calloc(1, sizeof(AsyncProgramCall));
    if (!call) return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    neograph_plugin_byte_span_v1 span = {request->input_json.data, request->input_json.size};
    call->val                         = extract_int_field(span, "value", 0);
    call->completion                  = completion;
    call->comp_ud                     = comp_ud;

#if defined(_WIN32)
    EnterCriticalSection(&binding->lock);
    call->next    = binding->head;
    binding->head = call;
    call->thread  = (HANDLE)_beginthreadex(NULL, 0, async_program_thread_proc, call, 0, NULL);
    if (call->thread == NULL) {
        binding->head = call->next;
        LeaveCriticalSection(&binding->lock);
        free(call);
        return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    }
    LeaveCriticalSection(&binding->lock);
#else
    pthread_mutex_lock(&binding->lock);
    call->next    = binding->head;
    binding->head = call;
    if (pthread_create(&call->thread, NULL, async_program_thread_proc, call) != 0) {
        binding->head = call->next;
        pthread_mutex_unlock(&binding->lock);
        free(call);
        return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    }
    call->started = 1;
    pthread_mutex_unlock(&binding->lock);
#endif
    return NEOGRAPH_PROGRAM_NATIVE_INVOKE_ACCEPTED;
}

static void program_double_async_destroy(void* userdata) {
    AsyncProgramBinding* binding = (AsyncProgramBinding*)userdata;
    if (!binding) return;
#if defined(_WIN32)
    EnterCriticalSection(&binding->lock);
    AsyncProgramCall* cur = binding->head;
    binding->head         = NULL;
    LeaveCriticalSection(&binding->lock);
    while (cur) {
        AsyncProgramCall* next = cur->next;
        if (cur->thread) {
            WaitForSingleObject(cur->thread, INFINITE);
            CloseHandle(cur->thread);
        }
        free(cur);
        cur = next;
    }
    DeleteCriticalSection(&binding->lock);
#else
    pthread_mutex_lock(&binding->lock);
    AsyncProgramCall* cur = binding->head;
    binding->head         = NULL;
    pthread_mutex_unlock(&binding->lock);
    while (cur) {
        AsyncProgramCall* next = cur->next;
        if (cur->started) {
            if (pthread_equal(pthread_self(), cur->thread)) {
                pthread_detach(cur->thread);
            } else {
                pthread_join(cur->thread, NULL);
            }
        }
        free(cur);
        cur = next;
    }
    pthread_mutex_destroy(&binding->lock);
#endif
    free(binding);
}

static int32_t program_double_async_create(void*                               userdata,
                                           neograph_program_native_binding_v1* out_binding,
                                           neograph_plugin_owned_bytes_v1*     out_error_utf8) {
    (void)userdata;
    if (!out_binding) {
        (void)set_owned_cstr(out_error_utf8, "null out_binding");
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    }
    AsyncProgramBinding* binding = (AsyncProgramBinding*)calloc(1, sizeof(AsyncProgramBinding));
    if (!binding) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
#if defined(_WIN32)
    InitializeCriticalSection(&binding->lock);
#else
    if (pthread_mutex_init(&binding->lock, NULL) != 0) {
        free(binding);
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
#endif
    out_binding->abi_version = NEOGRAPH_PROGRAM_NATIVE_ABI_V1;
    out_binding->struct_size = sizeof(neograph_program_native_binding_v1);
    out_binding->userdata    = binding;
    out_binding->invoke      = program_double_async_invoke;
    out_binding->cancel      = program_double_cancel;
    out_binding->destroy     = program_double_async_destroy;
    return NEOGRAPH_PLUGIN_OK;
}

typedef struct TestPluginBundle {
    TestPluginState                           state;
    neograph_plugin_node_descriptor_v1        nodes[6];
    neograph_plugin_tool_descriptor_v1        tools[2];
    neograph_plugin_program_control_descriptor_v1 controls[2];
    neograph_plugin_wasm_host_pack_descriptor_v1 wasm_host_packs[2];
    void*                                     wasm_pack_state;
} TestPluginBundle;

static int span_eq_cstr(neograph_plugin_byte_span_v1 span, const char* cstr) {
    size_t len = strlen(cstr);
    return span.size == len && span.data != NULL && memcmp(span.data, cstr, len) == 0;
}

static uint64_t extract_u64_field(neograph_plugin_byte_span_v1 span,
                                  const char*                  key,
                                  uint64_t                     fallback_value) {
    if (!span.data || span.size == 0) return fallback_value;
    char* copy = (char*)malloc(span.size + 1);
    if (!copy) return fallback_value;
    memcpy(copy, span.data, span.size);
    copy[span.size] = '\0';

    const char* val = find_json_value(copy, span.size, key);
    uint64_t    out = fallback_value;
    if (val && isdigit((unsigned char)*val)) {
        out = (uint64_t)strtoull(val, NULL, 10);
    }
    free(copy);
    return out;
}

#define TEST_DEVICE_TENSOR_MAGIC UINT64_C(0x4E47445649434531)

typedef struct TestDeviceTensor {
    uint64_t magic;
    uint32_t elem_count;
    float    values[4];
} TestDeviceTensor;

typedef struct VisionPackState {
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#else
    pthread_mutex_t  lock;
#endif
    uint64_t  alloc_count;
    uint64_t  release_count;
    uint64_t  device_alloc_count;
    uint64_t  device_release_count;
    uintptr_t last_created_ptr;
    uintptr_t last_seen_ptr;
} VisionPackState;

static void vision_lock(VisionPackState* st) {
#if defined(_WIN32)
    EnterCriticalSection(&st->lock);
#else
    pthread_mutex_lock(&st->lock);
#endif
}

static void vision_unlock(VisionPackState* st) {
#if defined(_WIN32)
    LeaveCriticalSection(&st->lock);
#else
    pthread_mutex_unlock(&st->lock);
#endif
}

static void release_host_image(void*       release_userdata,
                               const void* data_or_handle,
                               size_t      byte_length) {
    (void)byte_length;
    VisionPackState* st = (VisionPackState*)release_userdata;
    if (st) {
        vision_lock(st);
        st->release_count += 1;
        vision_unlock(st);
    }
    free((void*)data_or_handle);
}

static void release_device_tensor(void*       release_userdata,
                                  const void* data_or_handle,
                                  size_t      byte_length) {
    (void)byte_length;
    VisionPackState* st = (VisionPackState*)release_userdata;
    if (st) {
        vision_lock(st);
        st->device_release_count += 1;
        vision_unlock(st);
    }
    free((void*)data_or_handle);
}

static void vision_pack_destroy(void* userdata) {
    VisionPackState* st = (VisionPackState*)userdata;
    if (!st) return;
#if defined(_WIN32)
    DeleteCriticalSection(&st->lock);
#else
    pthread_mutex_destroy(&st->lock);
#endif
    free(st);
}

static int32_t vision_imgproc_invoke(void*                                         userdata,
                                     const neograph_plugin_wasm_host_op_request_v1* request,
                                     neograph_plugin_owned_bytes_v1*                out_result_json,
                                     neograph_plugin_owned_bytes_v1*                out_error_utf8) {
    VisionPackState* st = (VisionPackState*)userdata;
    if (!st || !request || !out_result_json) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    if (request->abi_version != NEOGRAPH_PLUGIN_ABI_V1 ||
        request->struct_size < sizeof(*request) || !request->arena ||
        !request->arena->adopt_artifact || !request->arena->resolve_artifact) {
        (void)set_owned_cstr(out_error_utf8, "invalid wasm_host_op_request");
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    }

    if (span_eq_cstr(request->op_name_utf8, "create_image")) {
        int width  = extract_int_field(request->args_json, "width", 16);
        int height = extract_int_field(request->args_json, "height", 16);
        int seed   = extract_int_field(request->args_json, "seed", 1);
        if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
            (void)set_owned_cstr(out_error_utf8, "invalid image dimensions");
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        size_t   len = (size_t)width * (size_t)height;
        uint8_t* buf = (uint8_t*)malloc(len);
        if (!buf) {
            (void)set_owned_cstr(out_error_utf8, "image allocation failed");
            return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        }
        for (size_t i = 0; i < len; ++i) {
            buf[i] = (uint8_t)((seed + (int)i) & 0xFF);
        }
        char meta[128];
        snprintf(meta, sizeof(meta), "{\"width\":%d,\"height\":%d}", width, height);

        neograph_plugin_owned_artifact_v1 owned;
        memset(&owned, 0, sizeof(owned));
        owned.abi_version      = NEOGRAPH_PLUGIN_ABI_V1;
        owned.struct_size      = sizeof(owned);
        owned.kind             = NEOGRAPH_PLUGIN_ARTIFACT_KIND_IMAGE;
        owned.flags            = NEOGRAPH_PLUGIN_ARTIFACT_FLAG_HOST_READ;
        owned.media_type_utf8  = cstr_span("image/x-raw-u8");
        owned.metadata_json    = cstr_span(meta);
        owned.data             = buf;
        owned.byte_length      = len;
        owned.release_userdata = st;
        owned.release          = release_host_image;

        uint64_t handle_id = 0;
        int32_t  rc =
            request->arena->adopt_artifact(request->arena->userdata, &owned, &handle_id);
        if (rc != NEOGRAPH_PLUGIN_OK) {
            free(buf);
            (void)set_owned_cstr(out_error_utf8, "adopt_artifact failed");
            return rc;
        }
        vision_lock(st);
        st->alloc_count += 1;
        st->last_created_ptr = (uintptr_t)buf;
        vision_unlock(st);

        char resp[192];
        snprintf(resp, sizeof(resp),
                 "{\"handle\":%llu,\"ptr\":%llu,\"byte_length\":%llu}",
                 (unsigned long long)handle_id, (unsigned long long)(uintptr_t)buf,
                 (unsigned long long)len);
        return set_owned_cstr(out_result_json, resp) == 0 ? NEOGRAPH_PLUGIN_OK
                                                          : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "threshold_count")) {
        uint64_t handle_id = extract_u64_field(request->args_json, "handle", 0);
        int      threshold = extract_int_field(request->args_json, "threshold", 128);
        neograph_plugin_artifact_view_v1 view;
        memset(&view, 0, sizeof(view));
        view.abi_version = NEOGRAPH_PLUGIN_ABI_V1;
        view.struct_size = sizeof(view);
        int32_t rc =
            request->arena->resolve_artifact(request->arena->userdata, handle_id, &view);
        if (rc != NEOGRAPH_PLUGIN_OK) {
            (void)set_owned_cstr(out_error_utf8, "resolve_artifact failed");
            return rc;
        }
        if (view.kind != NEOGRAPH_PLUGIN_ARTIFACT_KIND_IMAGE ||
            (view.flags & NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY) != 0 ||
            (!view.data && view.byte_length > 0)) {
            (void)set_owned_cstr(out_error_utf8, "artifact is not a host image");
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        const uint8_t* pixels = (const uint8_t*)view.data;
        uint64_t       count  = 0;
        for (size_t i = 0; i < view.byte_length; ++i) {
            if ((int)pixels[i] >= threshold) count += 1;
        }
        int same_ptr = 0;
        vision_lock(st);
        st->last_seen_ptr = (uintptr_t)view.data;
        same_ptr          = ((uintptr_t)view.data == st->last_created_ptr && st->last_created_ptr != 0);
        vision_unlock(st);

        char resp[192];
        snprintf(resp, sizeof(resp),
                 "{\"count\":%llu,\"same_ptr\":%s,\"ptr\":%llu,\"byte_length\":%llu}",
                 (unsigned long long)count, same_ptr ? "true" : "false",
                 (unsigned long long)(uintptr_t)view.data,
                 (unsigned long long)view.byte_length);
        return set_owned_cstr(out_result_json, resp) == 0 ? NEOGRAPH_PLUGIN_OK
                                                          : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "create_device_tensor")) {
        int base = extract_int_field(request->args_json, "base", 1);
        TestDeviceTensor* t = (TestDeviceTensor*)calloc(1, sizeof(TestDeviceTensor));
        if (!t) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        t->magic      = TEST_DEVICE_TENSOR_MAGIC;
        t->elem_count = 4;
        for (uint32_t i = 0; i < t->elem_count; ++i) {
            t->values[i] = (float)(base + (int)i);
        }

        neograph_plugin_owned_artifact_v1 owned;
        memset(&owned, 0, sizeof(owned));
        owned.abi_version      = NEOGRAPH_PLUGIN_ABI_V1;
        owned.struct_size      = sizeof(owned);
        owned.kind             = NEOGRAPH_PLUGIN_ARTIFACT_KIND_TENSOR;
        owned.flags            = NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY;
        owned.media_type_utf8  = cstr_span("application/x-device-f32");
        owned.metadata_json    = cstr_span("{\"shape\":[4],\"dtype\":\"f32\"}");
        owned.data             = NULL;
        owned.byte_length      = sizeof(float) * 4u;
        owned.opaque_handle    = t;
        owned.release_userdata = st;
        owned.release          = release_device_tensor;

        uint64_t handle_id = 0;
        int32_t  rc =
            request->arena->adopt_artifact(request->arena->userdata, &owned, &handle_id);
        if (rc != NEOGRAPH_PLUGIN_OK) {
            free(t);
            (void)set_owned_cstr(out_error_utf8, "adopt device tensor failed");
            return rc;
        }
        vision_lock(st);
        st->device_alloc_count += 1;
        vision_unlock(st);

        char resp[96];
        snprintf(resp, sizeof(resp), "{\"handle\":%llu}", (unsigned long long)handle_id);
        return set_owned_cstr(out_result_json, resp) == 0 ? NEOGRAPH_PLUGIN_OK
                                                          : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "sum_device_tensor")) {
        uint64_t handle_id = extract_u64_field(request->args_json, "handle", 0);
        neograph_plugin_artifact_view_v1 view;
        memset(&view, 0, sizeof(view));
        view.abi_version = NEOGRAPH_PLUGIN_ABI_V1;
        view.struct_size = sizeof(view);
        int32_t rc =
            request->arena->resolve_artifact(request->arena->userdata, handle_id, &view);
        if (rc != NEOGRAPH_PLUGIN_OK) {
            (void)set_owned_cstr(out_error_utf8, "resolve device tensor failed");
            return rc;
        }
        if (view.kind != NEOGRAPH_PLUGIN_ARTIFACT_KIND_TENSOR ||
            (view.flags & NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY) == 0 || view.data != NULL ||
            view.opaque_handle == NULL) {
            (void)set_owned_cstr(out_error_utf8, "artifact is not a device_only tensor");
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        const TestDeviceTensor* t = (const TestDeviceTensor*)view.opaque_handle;
        if (t->magic != TEST_DEVICE_TENSOR_MAGIC) {
            (void)set_owned_cstr(out_error_utf8, "device tensor magic mismatch");
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        double sum = 0.0;
        for (uint32_t i = 0; i < t->elem_count; ++i) sum += (double)t->values[i];
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"sum\":%.1f,\"elem_count\":%u}", sum,
                 (unsigned)t->elem_count);
        return set_owned_cstr(out_result_json, resp) == 0 ? NEOGRAPH_PLUGIN_OK
                                                          : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "stats")) {
        vision_lock(st);
        uint64_t ac = st->alloc_count;
        uint64_t rc = st->release_count;
        uint64_t dc = st->device_alloc_count;
        uint64_t dr = st->device_release_count;
        vision_unlock(st);
        char resp[192];
        snprintf(resp, sizeof(resp),
                 "{\"alloc_count\":%llu,\"release_count\":%llu,"
                 "\"device_alloc_count\":%llu,\"device_release_count\":%llu}",
                 (unsigned long long)ac, (unsigned long long)rc, (unsigned long long)dc,
                 (unsigned long long)dr);
        return set_owned_cstr(out_result_json, resp) == 0 ? NEOGRAPH_PLUGIN_OK
                                                          : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "slow_cancel")) {
        for (int i = 0; i < 400; ++i) {
            if (request->cancellation && request->cancellation->is_cancel_requested &&
                request->cancellation->is_cancel_requested(request->cancellation->userdata) != 0) {
                (void)set_owned_cstr(out_error_utf8, "cancelled in vision.imgproc");
                return NEOGRAPH_PLUGIN_ERR_CANCELLED;
            }
            sleep_short_ms();
        }
        return set_owned_cstr(out_result_json, "{\"done\":true}") == 0
                   ? NEOGRAPH_PLUGIN_OK
                   : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "fail_op")) {
        (void)set_owned_cstr(out_error_utf8, "intentional vision.imgproc failure");
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "oversize_result")) {
        size_t total = 4120;
        char*  big   = (char*)malloc(total + 1);
        if (!big) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        memcpy(big, "{\"blob\":\"", 9);
        memset(big + 9, 'A', 4096);
        memcpy(big + 9 + 4096, "\"}", 3);
        int ok = set_owned_cstr(out_result_json, big);
        free(big);
        return ok == 0 ? NEOGRAPH_PLUGIN_OK : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    if (span_eq_cstr(request->op_name_utf8, "adopt_bad_metadata")) {
        uint8_t* buf = (uint8_t*)malloc(8);
        if (!buf) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        memset(buf, 0x5A, 8);
        neograph_plugin_owned_artifact_v1 owned;
        memset(&owned, 0, sizeof(owned));
        owned.abi_version      = NEOGRAPH_PLUGIN_ABI_V1;
        owned.struct_size      = sizeof(owned);
        owned.kind             = NEOGRAPH_PLUGIN_ARTIFACT_KIND_BUFFER;
        owned.flags            = NEOGRAPH_PLUGIN_ARTIFACT_FLAG_HOST_READ;
        owned.media_type_utf8  = cstr_span("application/octet-stream");
        owned.metadata_json    = cstr_span("{bad");
        owned.data             = buf;
        owned.byte_length      = 8;
        owned.release_userdata = st;
        owned.release          = release_host_image;
        uint64_t handle_id     = 0;
        int32_t  rc =
            request->arena->adopt_artifact(request->arena->userdata, &owned, &handle_id);
        if (rc != NEOGRAPH_PLUGIN_OK) {
            free(buf);
        }
        char resp[64];
        snprintf(resp, sizeof(resp), "{\"rc\":%d}", (int)rc);
        return set_owned_cstr(out_result_json, resp) == 0 ? NEOGRAPH_PLUGIN_OK
                                                          : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }

    (void)set_owned_cstr(out_error_utf8, "unknown vision.imgproc op");
    return NEOGRAPH_PLUGIN_ERR_NOT_FOUND;
}

static int32_t vision_restricted_invoke(void*                                          userdata,
                                        const neograph_plugin_wasm_host_op_request_v1* request,
                                        neograph_plugin_owned_bytes_v1*                out_result_json,
                                        neograph_plugin_owned_bytes_v1*                out_error_utf8) {
    (void)userdata;
    if (!request || !out_result_json) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    if (span_eq_cstr(request->op_name_utf8, "secret")) {
        return set_owned_cstr(out_result_json, "{\"secret\":\"top\"}") == 0
                   ? NEOGRAPH_PLUGIN_OK
                   : NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
    (void)set_owned_cstr(out_error_utf8, "unknown vision.restricted op");
    return NEOGRAPH_PLUGIN_ERR_NOT_FOUND;
}

static void test_plugin_destroy(void* plugin_userdata) {
    TestPluginBundle* bundle = (TestPluginBundle*)plugin_userdata;
    if (!bundle) return;
    append_marker_line(bundle->state.destroy_marker_path, "plugin_destroy");
    free(bundle);
}

NEOGRAPH_PLUGIN_EXPORT int32_t neograph_plugin_entry_v1(
    uint32_t                        abi_version,
    neograph_plugin_descriptor_v1*  out_descriptor,
    neograph_plugin_owned_bytes_v1* out_error_utf8) {
    if (abi_version != NEOGRAPH_PLUGIN_ABI_V1 || !out_descriptor) {
        (void)set_owned_cstr(out_error_utf8, "unsupported ABI version");
        return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
    }

    TestPluginBundle* bundle = (TestPluginBundle*)calloc(1, sizeof(TestPluginBundle));
    if (!bundle) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;

    VisionPackState* vision_state = (VisionPackState*)calloc(1, sizeof(VisionPackState));
    if (!vision_state) {
        free(bundle);
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
#if defined(_WIN32)
    InitializeCriticalSection(&vision_state->lock);
#else
    if (pthread_mutex_init(&vision_state->lock, NULL) != 0) {
        free(vision_state);
        free(bundle);
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
#endif
    bundle->wasm_pack_state = vision_state;

    bundle->nodes[0].abi_version        = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->nodes[0].struct_size        = sizeof(bundle->nodes[0]);
    bundle->nodes[0].type_name_utf8     = cstr_span("c_counter");
    bundle->nodes[0].config_schema_json = cstr_span(
        "{\"type\":\"object\",\"properties\":{\"delta\":{\"type\":\"integer\"},"
        "\"mode\":{\"type\":\"string\"}}}");
    bundle->nodes[0].effects_json = cstr_span(
        "{\"reads\":[\"count\"],\"writes\":[\"count\"],\"exports\":[\"count\"]}");
    bundle->nodes[0].flags   = NEOGRAPH_PLUGIN_NODE_FLAG_NONE;
    bundle->nodes[0].create  = counter_create;
    bundle->nodes[0].run     = counter_run;
    bundle->nodes[0].destroy = counter_destroy;

    bundle->nodes[1].abi_version    = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->nodes[1].struct_size    = sizeof(bundle->nodes[1]);
    bundle->nodes[1].type_name_utf8 = cstr_span("c_inline_echo");
    bundle->nodes[1].flags          = NEOGRAPH_PLUGIN_NODE_FLAG_INLINE;
    bundle->nodes[1].create         = noop_node_create;
    bundle->nodes[1].run            = inline_echo_run;
    bundle->nodes[1].destroy        = noop_node_destroy;

    bundle->nodes[2].abi_version    = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->nodes[2].struct_size    = sizeof(bundle->nodes[2]);
    bundle->nodes[2].type_name_utf8 = cstr_span("c_router");
    bundle->nodes[2].effects_json = cstr_span(
        "{\"reads\":[\"fanout\"],\"writes\":[\"routed\"],\"control\":[\"goto\",\"send\"]}");
    bundle->nodes[2].create         = noop_node_create;
    bundle->nodes[2].run            = router_run;
    bundle->nodes[2].destroy        = noop_node_destroy;

    bundle->nodes[3].abi_version    = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->nodes[3].struct_size    = sizeof(bundle->nodes[3]);
    bundle->nodes[3].type_name_utf8 = cstr_span("c_interrupt");
    bundle->nodes[3].create         = noop_node_create;
    bundle->nodes[3].run            = interrupt_run;
    bundle->nodes[3].destroy        = noop_node_destroy;

    bundle->nodes[4].abi_version    = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->nodes[4].struct_size    = sizeof(bundle->nodes[4]);
    bundle->nodes[4].type_name_utf8 = cstr_span("c_author_fail");
    bundle->nodes[4].create         = noop_node_create;
    bundle->nodes[4].run            = author_fail_run;
    bundle->nodes[4].destroy        = noop_node_destroy;

    bundle->nodes[5].abi_version      = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->nodes[5].struct_size      = sizeof(bundle->nodes[5]);
    bundle->nodes[5].type_name_utf8   = cstr_span("c_cancellable_wait");
    bundle->nodes[5].factory_userdata = &bundle->state;
    bundle->nodes[5].create           = wait_create;
    bundle->nodes[5].run              = wait_run;
    bundle->nodes[5].destroy          = wait_destroy;

    bundle->tools[0].abi_version      = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->tools[0].struct_size      = sizeof(bundle->tools[0]);
    bundle->tools[0].name_utf8        = cstr_span("c_add");
    bundle->tools[0].description_utf8 = cstr_span("Add two integers in native C.");
    bundle->tools[0].parameters_schema_json = cstr_span(
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"integer\"},"
        "\"b\":{\"type\":\"integer\"}},\"required\":[\"a\",\"b\"],"
        "\"additionalProperties\":false}");
    bundle->tools[0].strict  = 1;
    bundle->tools[0].execute = tool_add_execute;

    bundle->tools[1].abi_version            = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->tools[1].struct_size            = sizeof(bundle->tools[1]);
    bundle->tools[1].name_utf8              = cstr_span("c_cancellable_tool");
    bundle->tools[1].description_utf8       = cstr_span("Sleep until cancelled.");
    bundle->tools[1].parameters_schema_json = cstr_span("{\"type\":\"object\"}");
    bundle->tools[1].strict                 = 0;
    bundle->tools[1].execute                = tool_wait_execute;

    bundle->controls[0].abi_version    = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->controls[0].struct_size    = sizeof(bundle->controls[0]);
    bundle->controls[0].name_utf8      = cstr_span("c_program_double");
    bundle->controls[0].create_binding = program_double_create;

    bundle->controls[1].abi_version    = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->controls[1].struct_size    = sizeof(bundle->controls[1]);
    bundle->controls[1].name_utf8      = cstr_span("c_program_double_async");
    bundle->controls[1].create_binding = program_double_async_create;

    bundle->wasm_host_packs[0].abi_version          = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->wasm_host_packs[0].struct_size          = sizeof(bundle->wasm_host_packs[0]);
    bundle->wasm_host_packs[0].pack_name_utf8       = cstr_span("vision.imgproc");
    bundle->wasm_host_packs[0].capability_name_utf8 = cstr_span("vision.imgproc");
    bundle->wasm_host_packs[0].userdata             = vision_state;
    bundle->wasm_host_packs[0].invoke_op            = vision_imgproc_invoke;
    bundle->wasm_host_packs[0].destroy              = vision_pack_destroy;

    bundle->wasm_host_packs[1].abi_version          = NEOGRAPH_PLUGIN_ABI_V1;
    bundle->wasm_host_packs[1].struct_size          = sizeof(bundle->wasm_host_packs[1]);
    bundle->wasm_host_packs[1].pack_name_utf8       = cstr_span("vision.restricted");
    bundle->wasm_host_packs[1].capability_name_utf8 = cstr_span("vision.restricted");
    bundle->wasm_host_packs[1].userdata             = NULL;
    bundle->wasm_host_packs[1].invoke_op            = vision_restricted_invoke;
    bundle->wasm_host_packs[1].destroy              = NULL;

    memset(out_descriptor, 0, sizeof(*out_descriptor));
    out_descriptor->abi_version           = NEOGRAPH_PLUGIN_ABI_V1;
    out_descriptor->struct_size           = sizeof(*out_descriptor);
    out_descriptor->plugin_name_utf8      = cstr_span("neograph.test.native_plugin");
    out_descriptor->plugin_version_utf8   = cstr_span("1.0.0");
    out_descriptor->plugin_userdata       = bundle;
    out_descriptor->plugin_destroy        = test_plugin_destroy;
    out_descriptor->nodes                 = bundle->nodes;
    out_descriptor->node_count            = 6;
    out_descriptor->tools                 = bundle->tools;
    out_descriptor->tool_count            = 2;
    out_descriptor->program_controls      = bundle->controls;
    out_descriptor->program_control_count = 2;
    return NEOGRAPH_PLUGIN_OK;
}

NEOGRAPH_PLUGIN_EXPORT int32_t neograph_plugin_query_resources_v1(
    uint32_t abi_version, void* userdata, neograph_plugin_resources_v1* out_descriptor) {
    TestPluginBundle* bundle = (TestPluginBundle*)userdata;
    if (abi_version != NEOGRAPH_PLUGIN_ABI_V1 || !bundle || !out_descriptor)
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    out_descriptor->abi_version = abi_version;
    out_descriptor->struct_size = sizeof(*out_descriptor);
    out_descriptor->manifest_json = cstr_span("{\"schema_version\":1}");
    out_descriptor->skill_markdown = cstr_span("Inspect the fixture.");
    out_descriptor->wasm_host_packs       = bundle->wasm_host_packs;
    out_descriptor->wasm_host_pack_count  = 2;
    return NEOGRAPH_PLUGIN_OK;
}
