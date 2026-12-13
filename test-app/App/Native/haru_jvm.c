// Boots Eclipse OpenJ9 (linked statically into the app, interpreter only) and the extension host on
// it, and moves JSON-RPC messages and HTTP exchanges between the host and Swift.
//
// The host's JNI surface (oneechan.host.embedded.EmbeddedBridge):
//   static String start(byte[] configJson)               null on success, else an error message
//   static void   call(long requestId, byte[] request)    the reply comes back through complete()
//   static void   fetchResult(long id, byte[] meta, byte[] body)
//   native complete(long requestId, byte[] response), emit(byte[] event),
//          fetch(long id, byte[] meta, byte[] body), fetchCancel(long id)   registered here
#include "haru_jvm.h"
#include "haru_graphics.h"
#include "haru_js.h"

#include <stdlib.h>
#include <string.h>

#if __has_include(<jni.h>)

#include <jni.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>

static JavaVM *vm;
static jclass bridge;
static jmethodID call_method;
static jmethodID fetch_result_method;
static haru_callbacks callbacks;
static volatile int32_t running;

static pthread_key_t attached_key;
static pthread_once_t attached_once = PTHREAD_ONCE_INIT;

// MARK: - Threads

static void detach_thread(void *unused) {
    (void)unused;
    if (vm) (*vm)->DetachCurrentThread(vm);
}

static void make_attached_key(void) {
    pthread_key_create(&attached_key, detach_thread);
}

/// The calling thread's JNIEnv, attaching it (as a daemon) the first time. Detached when the thread ends.
static JNIEnv *thread_env(void) {
    if (!vm) return NULL;
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_21) == JNI_OK) return env;
    JavaVMAttachArgs args = {JNI_VERSION_21, "haru-native", NULL};
    if ((*vm)->AttachCurrentThreadAsDaemon(vm, (void **)&env, &args) != JNI_OK) return NULL;
    pthread_once(&attached_once, make_attached_key);
    pthread_setspecific(attached_key, (void *)1);
    return env;
}

static void clear_exception(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
}

static jbyteArray new_bytes(JNIEnv *env, const uint8_t *bytes, int32_t length) {
    if (length < 0) return NULL;
    jbyteArray array = (*env)->NewByteArray(env, length);
    if (!array) return NULL;
    if (length > 0) (*env)->SetByteArrayRegion(env, array, 0, length, (const jbyte *)bytes);
    return array;
}

// MARK: - Natives the host calls

static void JNICALL native_complete(JNIEnv *env, jclass unused, jlong request_id, jbyteArray response) {
    (void)unused;
    if (!callbacks.complete || !response) return;
    jsize length = (*env)->GetArrayLength(env, response);
    jbyte *bytes = (*env)->GetByteArrayElements(env, response, NULL);
    if (!bytes) return;
    callbacks.complete((int64_t)request_id, (const uint8_t *)bytes, (int32_t)length);
    (*env)->ReleaseByteArrayElements(env, response, bytes, JNI_ABORT);
}

static void JNICALL native_emit(JNIEnv *env, jclass unused, jbyteArray event) {
    (void)unused;
    if (!callbacks.emit || !event) return;
    jsize length = (*env)->GetArrayLength(env, event);
    jbyte *bytes = (*env)->GetByteArrayElements(env, event, NULL);
    if (!bytes) return;
    callbacks.emit((const uint8_t *)bytes, (int32_t)length);
    (*env)->ReleaseByteArrayElements(env, event, bytes, JNI_ABORT);
}

static void JNICALL native_fetch(JNIEnv *env, jclass unused, jlong id, jbyteArray meta, jbyteArray body) {
    (void)unused;
    if (!callbacks.fetch || !meta) return;
    jsize meta_length = (*env)->GetArrayLength(env, meta);
    jbyte *meta_bytes = (*env)->GetByteArrayElements(env, meta, NULL);
    jsize body_length = body ? (*env)->GetArrayLength(env, body) : -1;
    jbyte *body_bytes = body ? (*env)->GetByteArrayElements(env, body, NULL) : NULL;
    if (meta_bytes) {
        callbacks.fetch((int64_t)id, (const uint8_t *)meta_bytes, (int32_t)meta_length,
                        (const uint8_t *)body_bytes, body_bytes ? (int32_t)body_length : -1);
    }
    if (meta_bytes) (*env)->ReleaseByteArrayElements(env, meta, meta_bytes, JNI_ABORT);
    if (body_bytes) (*env)->ReleaseByteArrayElements(env, body, body_bytes, JNI_ABORT);
}

static void JNICALL native_fetch_cancel(JNIEnv *env, jclass unused, jlong id) {
    (void)env;
    (void)unused;
    if (callbacks.fetch_cancel) callbacks.fetch_cancel((int64_t)id);
}

// MARK: - VM hooks

static jint JNICALL vm_vfprintf(FILE *stream, const char *format, va_list args) {
    (void)stream;
    char line[4096];
    int n = vsnprintf(line, sizeof line, format, args);
    if (callbacks.log) callbacks.log(line);
    return n;
}

/// System.exit() from an extension must not end the app: the calling thread is parked instead.
static void JNICALL vm_exit(jint code) {
    char line[96];
    snprintf(line, sizeof line, "The Java engine asked to exit with status %d; ignored.\n", (int)code);
    if (callbacks.log) callbacks.log(line);
    running = 0;
    for (;;) sleep(3600);
}

// MARK: - Boot

struct boot {
    const char *const *options;
    int32_t option_count;
    const char *config_json;
    char *error;
};

static char *copy_message(const char *prefix, const char *detail) {
    size_t size = strlen(prefix) + (detail ? strlen(detail) : 0) + 4;
    char *message = malloc(size);
    if (!message) return NULL;
    snprintf(message, size, "%s%s%s", prefix, detail ? ": " : "", detail ? detail : "");
    return message;
}

/// The pending exception as text ("java.lang.ClassNotFoundException: ..."), cleared.
static char *exception_message(JNIEnv *env, const char *prefix) {
    jthrowable thrown = (*env)->ExceptionOccurred(env);
    if (!thrown) return copy_message(prefix, NULL);
    (*env)->ExceptionDescribe(env);
    (*env)->ExceptionClear(env);
    char *message = NULL;
    jclass throwable = (*env)->FindClass(env, "java/lang/Throwable");
    jmethodID to_string = throwable ? (*env)->GetMethodID(env, throwable, "toString", "()Ljava/lang/String;") : NULL;
    jstring text = to_string ? (jstring)(*env)->CallObjectMethod(env, thrown, to_string) : NULL;
    if (text && !(*env)->ExceptionCheck(env)) {
        const char *utf = (*env)->GetStringUTFChars(env, text, NULL);
        message = copy_message(prefix, utf);
        (*env)->ReleaseStringUTFChars(env, text, utf);
    } else {
        (*env)->ExceptionClear(env);
        message = copy_message(prefix, NULL);
    }
    return message;
}

static void *boot_thread(void *argument) {
    struct boot *boot = argument;
    int32_t count = boot->option_count + 2;
    JavaVMOption *options = calloc((size_t)count, sizeof *options);
    if (!options) {
        boot->error = copy_message("Out of memory", NULL);
        return NULL;
    }
    for (int32_t i = 0; i < boot->option_count; i++) options[i].optionString = (char *)boot->options[i];
    options[boot->option_count].optionString = "vfprintf";
    options[boot->option_count].extraInfo = (void *)vm_vfprintf;
    options[boot->option_count + 1].optionString = "exit";
    options[boot->option_count + 1].extraInfo = (void *)vm_exit;

    JavaVMInitArgs args = {.version = JNI_VERSION_21, .nOptions = count, .options = options, .ignoreUnrecognized = JNI_FALSE};
    JNIEnv *env = NULL;
    JavaVM *created = NULL;
    jint rc = JNI_CreateJavaVM(&created, (void **)&env, &args);
    free(options);
    if (rc != JNI_OK || !created) {
        char detail[64];
        snprintf(detail, sizeof detail, "JNI_CreateJavaVM returned %d", (int)rc);
        boot->error = copy_message("The Java engine did not start", detail);
        return NULL;
    }
    vm = created;

    jclass local = (*env)->FindClass(env, "oneechan/host/embedded/EmbeddedBridge");
    if (!local) {
        boot->error = exception_message(env, "The extension host was not found");
        (*vm)->DetachCurrentThread(vm);
        return NULL;
    }
    bridge = (jclass)(*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);

    JNINativeMethod natives[] = {
        {"complete", "(J[B)V", (void *)native_complete},
        {"emit", "([B)V", (void *)native_emit},
        {"fetch", "(J[B[B)V", (void *)native_fetch},
        {"fetchCancel", "(J)V", (void *)native_fetch_cancel},
    };
    if ((*env)->RegisterNatives(env, bridge, natives, (jint)(sizeof natives / sizeof natives[0])) != 0) {
        boot->error = exception_message(env, "Could not connect to the extension host");
        (*vm)->DetachCurrentThread(vm);
        return NULL;
    }

    // Images for extensions (BitmapFactory, Canvas) on CoreGraphics; without it they have none.
    int graphics = haru_graphics_register(env);
    if (graphics != 0 && callbacks.log) callbacks.log("Native graphics not registered; image-editing extensions may fail.");
    // Scripts on JavaScriptCore instead of Rhino.
    int javascript = haru_js_register(env);
    if (javascript != 0 && callbacks.log) callbacks.log("JavaScriptCore not registered; scripts run on Rhino.");

    jmethodID start = (*env)->GetStaticMethodID(env, bridge, "start", "([B)Ljava/lang/String;");
    call_method = (*env)->GetStaticMethodID(env, bridge, "call", "(J[B)V");
    fetch_result_method = (*env)->GetStaticMethodID(env, bridge, "fetchResult", "(J[B[B)V");
    if (!start || !call_method || !fetch_result_method) {
        boot->error = exception_message(env, "The extension host is a different version");
        (*vm)->DetachCurrentThread(vm);
        return NULL;
    }

    jbyteArray config = new_bytes(env, (const uint8_t *)boot->config_json, (int32_t)strlen(boot->config_json));
    jstring problem = (jstring)(*env)->CallStaticObjectMethod(env, bridge, start, config);
    if ((*env)->ExceptionCheck(env)) {
        boot->error = exception_message(env, "The extension host failed to start");
    } else if (problem) {
        const char *utf = (*env)->GetStringUTFChars(env, problem, NULL);
        boot->error = copy_message("The extension host failed to start", utf);
        (*env)->ReleaseStringUTFChars(env, problem, utf);
    } else {
        running = 1;
    }
    if (config) (*env)->DeleteLocalRef(env, config);
    (*vm)->DetachCurrentThread(vm);
    return NULL;
}

char *haru_jvm_start(const char *const *options, int32_t option_count, const char *config_json, haru_callbacks given) {
    if (running) return NULL;
    if (vm) return copy_message("The Java engine already failed once; restart Haru to try again", NULL);
    callbacks = given;
    struct boot boot = {.options = options, .option_count = option_count, .config_json = config_json, .error = NULL};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t thread;
    if (pthread_create(&thread, &attr, boot_thread, &boot) != 0) {
        pthread_attr_destroy(&attr);
        return copy_message("Could not create the engine thread", NULL);
    }
    pthread_attr_destroy(&attr);
    pthread_join(thread, NULL);
    return boot.error;
}

// MARK: - Calls from Swift

int32_t haru_jvm_call(int64_t request_id, const uint8_t *bytes, int32_t length) {
    if (!running) return -1;
    JNIEnv *env = thread_env();
    if (!env) return -1;
    jbyteArray request = new_bytes(env, bytes, length);
    if (!request) {
        clear_exception(env);
        return -1;
    }
    (*env)->CallStaticVoidMethod(env, bridge, call_method, (jlong)request_id, request);
    int32_t status = (*env)->ExceptionCheck(env) ? -1 : 0;
    clear_exception(env);
    (*env)->DeleteLocalRef(env, request);
    return status;
}

void haru_jvm_fetch_result(int64_t id, const uint8_t *meta, int32_t meta_length, const uint8_t *body, int32_t body_length) {
    if (!running) return;
    JNIEnv *env = thread_env();
    if (!env) return;
    jbyteArray meta_array = new_bytes(env, meta, meta_length);
    jbyteArray body_array = body_length >= 0 ? new_bytes(env, body, body_length) : NULL;
    if (meta_array) {
        (*env)->CallStaticVoidMethod(env, bridge, fetch_result_method, (jlong)id, meta_array, body_array);
    }
    clear_exception(env);
    if (meta_array) (*env)->DeleteLocalRef(env, meta_array);
    if (body_array) (*env)->DeleteLocalRef(env, body_array);
}

int32_t haru_jvm_is_running(void) {
    return running;
}

#else // Built without the engine (vendor/haru-engine missing): everything reports that.

char *haru_jvm_start(const char *const *options, int32_t option_count, const char *config_json, haru_callbacks given) {
    (void)options;
    (void)option_count;
    (void)config_json;
    (void)given;
    return strdup("This build of Haru doesn't include the extension engine.");
}

int32_t haru_jvm_call(int64_t request_id, const uint8_t *bytes, int32_t length) {
    (void)request_id;
    (void)bytes;
    (void)length;
    return -1;
}

void haru_jvm_fetch_result(int64_t id, const uint8_t *meta, int32_t meta_length, const uint8_t *body, int32_t body_length) {
    (void)id;
    (void)meta;
    (void)meta_length;
    (void)body;
    (void)body_length;
}

int32_t haru_jvm_is_running(void) {
    return 0;
}

#endif
