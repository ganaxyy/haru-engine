// Haru's bridge to the Java engine (Eclipse OpenJ9, linked statically) and the extension host
// running on it. Plain C so Swift can call it through the bridging header.
#ifndef HARU_JVM_H
#define HARU_JVM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// A reply to haru_jvm_call: UTF-8 JSON. The bytes are only valid during the call.
typedef void (*haru_complete_fn)(int64_t request_id, const uint8_t *bytes, int32_t length);
/// An event from the host (UTF-8 JSON).
typedef void (*haru_emit_fn)(const uint8_t *bytes, int32_t length);
/// An HTTP request for the app to perform: metadata JSON and a raw body (body_length -1 = no body).
typedef void (*haru_fetch_fn)(int64_t id, const uint8_t *meta, int32_t meta_length, const uint8_t *body, int32_t body_length);
/// The host no longer needs the answer to request `id`.
typedef void (*haru_fetch_cancel_fn)(int64_t id);
/// A line the VM printed through its vfprintf hook.
typedef void (*haru_log_fn)(const char *line);

typedef struct {
    haru_complete_fn complete;
    haru_emit_fn emit;
    haru_fetch_fn fetch;
    haru_fetch_cancel_fn fetch_cancel;
    haru_log_fn log;
} haru_callbacks;

/// Boots the VM with `options` (each a full option string) and starts the extension host with
/// `config_json`. Blocks while the VM boots, on a thread of its own with a large stack.
/// Returns NULL on success, else a message the caller must free().
char *haru_jvm_start(const char *const *options, int32_t option_count, const char *config_json, haru_callbacks callbacks);

/// Sends one JSON-RPC request. The reply arrives through `complete` with the same id.
/// Returns 0 when the request was handed over, -1 when it wasn't (no reply will come).
int32_t haru_jvm_call(int64_t request_id, const uint8_t *bytes, int32_t length);

/// The app's answer to a fetch: metadata JSON and the raw body (body_length -1 = none).
void haru_jvm_fetch_result(int64_t id, const uint8_t *meta, int32_t meta_length, const uint8_t *body, int32_t body_length);

/// 1 once the host is running.
int32_t haru_jvm_is_running(void);

#ifdef __cplusplus
}
#endif

#endif
