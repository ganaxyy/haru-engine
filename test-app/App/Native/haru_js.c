// app.cash.quickjs for extensions, on JavaScriptCore: the natives of the host's
// oneechan.host.platform.NativeJs (see JavaScriptCoreJsEngine.kt and JsValues.kt in
// oneechan-runtime). Without them the host runs scripts on Rhino inside the interpreter-only JVM,
// which is far slower for the page-decoding scripts some sources run.
//
// Each evaluation runs on a native thread with a large stack while the calling (JVM) thread waits
// and serves the calls scripts make to bound host objects. Values cross between the two threads as
// plain C trees (HValue), so JavaScriptCore is only touched by the script thread during a run and
// the JVM only by the calling thread.
#include "haru_js.h"

#if __has_include(<jni.h>) && __has_include(<JavaScriptCore/JavaScriptCore.h>)

#include <jni.h>
#include <JavaScriptCore/JavaScriptCore.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define WORKER_STACK_SIZE (16u * 1024u * 1024u)
#define MAX_DEPTH 512

// MARK: Values crossing threads

typedef enum { HV_UNDEFINED, HV_NULL, HV_BOOL, HV_NUMBER, HV_STRING, HV_ARRAY, HV_UNSUPPORTED } HKind;

typedef struct HValue {
    HKind kind;
    bool boolean;
    double number;
    uint16_t *chars; // HV_STRING, HV_UNSUPPORTED (its description)
    size_t length;
    struct HValue *items; // HV_ARRAY
    size_t count;
} HValue;

static void hvalue_clear(HValue *value) {
    if (!value) return;
    free(value->chars);
    for (size_t i = 0; i < value->count; i++) hvalue_clear(&value->items[i]);
    free(value->items);
    memset(value, 0, sizeof *value);
}

static void hstring_from_js(JSStringRef string, uint16_t **chars, size_t *length) {
    size_t count = JSStringGetLength(string);
    uint16_t *copy = malloc((count ? count : 1) * sizeof(uint16_t));
    if (copy && count) memcpy(copy, JSStringGetCharactersPtr(string), count * sizeof(uint16_t));
    *chars = copy;
    *length = copy ? count : 0;
}

static void hstring_from_utf8(const char *text, uint16_t **chars, size_t *length) {
    JSStringRef string = JSStringCreateWithUTF8CString(text);
    hstring_from_js(string, chars, length);
    JSStringRelease(string);
}

// MARK: Contexts

typedef struct JsCall JsCall;

typedef struct {
    JSContextGroupRef group;
    JSGlobalContextRef context;
    JsCall *current; // the evaluation running now (nested ones stack through `previous`)
} HaruJs;

typedef struct {
    HaruJs *js;
    int id;
    int method;
} HostFunction;

enum { STATE_RUNNING, STATE_HOST_REQUEST, STATE_HOST_REPLY, STATE_DONE };
enum { REPLY_VALUE, REPLY_JS_ERROR, REPLY_THROWABLE };
enum { OUTCOME_VALUE, OUTCOME_JS_ERROR, OUTCOME_THROWABLE };
enum { CALL_EVALUATE, CALL_COMPILE };

struct JsCall {
    HaruJs *js;
    int kind;
    JSStringRef script;
    JSStringRef url;

    pthread_mutex_t lock;
    pthread_cond_t cond;
    int state;

    // A host call the script made, for the calling thread.
    int request_id;
    int request_method;
    HValue *request_args;
    size_t request_count;

    // Its answer.
    int reply_kind;
    HValue reply;
    uint16_t *reply_type;
    size_t reply_type_length;
    uint16_t *reply_message;
    size_t reply_message_length;

    // A host method's exception (calling thread) and the JS error that carries it (script thread).
    jobject throwable;
    JSValueRef host_error;

    // The result.
    int outcome;
    HValue result;
    uint16_t *error;
    size_t error_length;
};

static atomic_int live_contexts;
static JSClassRef host_function_class;
static pthread_once_t class_once = PTHREAD_ONCE_INIT;

// JVM classes and methods, resolved at registration.
static jclass object_class, boolean_class, integer_class, number_class, string_class, character_class, object_array_class;
static jclass js_values_class, unsupported_class, js_error_class, quickjs_exception_class, native_js_class, illegal_state_class;
static jmethodID boolean_value_of, boolean_value, integer_value, number_double_value, character_value;
static jmethodID js_values_number, js_values_boxed_array, unsupported_init, js_error_type, throwable_message;
static jmethodID quickjs_init_string, quickjs_init_throwable, invoke_host;
static jfieldID js_values_undefined;

// MARK: Script thread side

static JSValueRef call_host_function(JSContextRef ctx, JSObjectRef function, JSObjectRef this_object, size_t argc, const JSValueRef argv[], JSValueRef *exception);

static void finalize_host_function(JSObjectRef object) { free(JSObjectGetPrivate(object)); }

static void create_class(void) {
    JSClassDefinition definition = kJSClassDefinitionEmpty;
    definition.className = "HostFunction";
    definition.callAsFunction = call_host_function;
    definition.finalize = finalize_host_function;
    host_function_class = JSClassCreate(&definition);
}

static void js_string_of(JSContextRef ctx, JSValueRef value, uint16_t **chars, size_t *length) {
    JSValueRef failed = NULL;
    JSStringRef string = JSValueToStringCopy(ctx, value, &failed);
    if (!string || failed) {
        if (string) JSStringRelease(string);
        hstring_from_utf8("(null)", chars, length);
        return;
    }
    hstring_from_js(string, chars, length);
    JSStringRelease(string);
}

static void set_cannot_marshal(JSContextRef ctx, JSValueRef value, const char *fixed, uint16_t **error, size_t *length) {
    uint16_t *description = NULL;
    size_t description_length = 0;
    if (fixed) hstring_from_utf8(fixed, &description, &description_length);
    else js_string_of(ctx, value, &description, &description_length);
    static const char prefix[] = "Cannot marshal value ", suffix[] = " to Java";
    size_t total = (sizeof prefix - 1) + description_length + (sizeof suffix - 1);
    uint16_t *out = malloc(total * sizeof(uint16_t));
    if (out) {
        size_t k = 0;
        for (size_t i = 0; i < sizeof prefix - 1; i++) out[k++] = (uint16_t)prefix[i];
        if (description_length) memcpy(out + k, description, description_length * sizeof(uint16_t));
        k += description_length;
        for (size_t i = 0; i < sizeof suffix - 1; i++) out[k++] = (uint16_t)suffix[i];
    }
    free(description);
    free(*error);
    *error = out;
    *length = out ? total : 0;
}

/// A JS value as Java will see it. `depth` is 0 for a completion value, > 0 inside its arrays
/// (where objects are refused), < 0 for host method arguments (objects pass as descriptions).
static bool to_hvalue(JSContextRef ctx, JSValueRef value, int depth, HValue *out, uint16_t **error, size_t *error_length) {
    memset(out, 0, sizeof *out);
    switch (JSValueGetType(ctx, value)) {
    case kJSTypeUndefined:
    case kJSTypeNull:
        out->kind = HV_NULL;
        return true;
    case kJSTypeBoolean:
        out->kind = HV_BOOL;
        out->boolean = JSValueToBoolean(ctx, value);
        return true;
    case kJSTypeNumber:
        out->kind = HV_NUMBER;
        out->number = JSValueToNumber(ctx, value, NULL);
        return true;
    case kJSTypeString: {
        JSStringRef string = JSValueToStringCopy(ctx, value, NULL);
        out->kind = HV_STRING;
        if (string) {
            hstring_from_js(string, &out->chars, &out->length);
            JSStringRelease(string);
        }
        return true;
    }
    default:
        break;
    }
    if (JSValueIsObject(ctx, value) && JSValueIsArray(ctx, value)) {
        int magnitude = depth < 0 ? -depth : depth;
        if (magnitude >= MAX_DEPTH) {
            if (depth < 0) {
                out->kind = HV_UNSUPPORTED;
                hstring_from_utf8("(nested too deeply)", &out->chars, &out->length);
                return true;
            }
            set_cannot_marshal(ctx, value, "(nested too deeply)", error, error_length);
            return false;
        }
        JSObjectRef array = JSValueToObject(ctx, value, NULL);
        JSStringRef length_name = JSStringCreateWithUTF8CString("length");
        double length = JSValueToNumber(ctx, JSObjectGetProperty(ctx, array, length_name, NULL), NULL);
        JSStringRelease(length_name);
        size_t count = length > 0 && length < 1e9 ? (size_t)length : 0;
        out->kind = HV_ARRAY;
        out->items = calloc(count ? count : 1, sizeof(HValue));
        if (!out->items) return true;
        out->count = count;
        int inner = depth < 0 ? depth - 1 : depth + 1;
        for (size_t i = 0; i < count; i++) {
            JSValueRef item = JSObjectGetPropertyAtIndex(ctx, array, (unsigned)i, NULL);
            if (!to_hvalue(ctx, item ? item : JSValueMakeUndefined(ctx), inner, &out->items[i], error, error_length)) {
                out->count = i;
                hvalue_clear(out);
                return false;
            }
        }
        return true;
    }
    // Objects, functions, symbols, BigInts: no Java value.
    if (depth == 0) {
        out->kind = HV_NULL;
        return true;
    }
    if (depth > 0) {
        set_cannot_marshal(ctx, value, NULL, error, error_length);
        return false;
    }
    out->kind = HV_UNSUPPORTED;
    js_string_of(ctx, value, &out->chars, &out->length);
    return true;
}

static JSValueRef from_hvalue(JSContextRef ctx, const HValue *value) {
    switch (value->kind) {
    case HV_NULL: return JSValueMakeNull(ctx);
    case HV_BOOL: return JSValueMakeBoolean(ctx, value->boolean);
    case HV_NUMBER: return JSValueMakeNumber(ctx, value->number);
    case HV_STRING:
    case HV_UNSUPPORTED: {
        JSStringRef string = JSStringCreateWithCharacters(value->chars, value->length);
        JSValueRef result = JSValueMakeString(ctx, string);
        JSStringRelease(string);
        return result;
    }
    case HV_ARRAY: {
        JSValueRef *items = calloc(value->count ? value->count : 1, sizeof(JSValueRef));
        if (!items) return JSValueMakeNull(ctx);
        for (size_t i = 0; i < value->count; i++) items[i] = from_hvalue(ctx, &value->items[i]);
        JSObjectRef array = JSObjectMakeArray(ctx, value->count, items, NULL);
        free(items);
        return array ? array : JSValueMakeNull(ctx);
    }
    default:
        return JSValueMakeUndefined(ctx);
    }
}

/// `new <type>(message)`, falling back to a plain Error.
static JSObjectRef make_error(JSContextRef ctx, const uint16_t *type, size_t type_length, const uint16_t *message, size_t message_length) {
    JSStringRef text = JSStringCreateWithCharacters(message, message_length);
    JSValueRef argument = JSValueMakeString(ctx, text);
    JSStringRelease(text);
    if (type && type_length) {
        JSStringRef name = JSStringCreateWithCharacters(type, type_length);
        JSValueRef constructor = JSObjectGetProperty(ctx, JSContextGetGlobalObject(ctx), name, NULL);
        JSStringRelease(name);
        if (constructor && JSValueIsObject(ctx, constructor)) {
            JSObjectRef object = JSValueToObject(ctx, constructor, NULL);
            if (object && JSObjectIsConstructor(ctx, object)) {
                JSObjectRef error = JSObjectCallAsConstructor(ctx, object, 1, &argument, NULL);
                if (error) return error;
            }
        }
    }
    return JSObjectMakeError(ctx, 1, &argument, NULL);
}

static JSValueRef call_host_function(JSContextRef ctx, JSObjectRef function, JSObjectRef this_object, size_t argc, const JSValueRef argv[], JSValueRef *exception) {
    HostFunction *host = JSObjectGetPrivate(function);
    JsCall *call = host ? host->js->current : NULL;
    if (!call) {
        static const uint16_t text[] = {'N', 'o', ' ', 'e', 'v', 'a', 'l', 'u', 'a', 't', 'i', 'o', 'n'};
        *exception = make_error(ctx, NULL, 0, text, sizeof text / sizeof text[0]);
        return JSValueMakeUndefined(ctx);
    }
    HValue *args = calloc(argc ? argc : 1, sizeof(HValue));
    for (size_t i = 0; args && i < argc; i++) to_hvalue(ctx, argv[i], -1, &args[i], NULL, NULL);

    pthread_mutex_lock(&call->lock);
    call->request_id = host->id;
    call->request_method = host->method;
    call->request_args = args;
    call->request_count = args ? argc : 0;
    call->state = STATE_HOST_REQUEST;
    pthread_cond_broadcast(&call->cond);
    while (call->state != STATE_HOST_REPLY) pthread_cond_wait(&call->cond, &call->lock);
    call->state = STATE_RUNNING;
    int kind = call->reply_kind;
    HValue reply = call->reply;
    memset(&call->reply, 0, sizeof call->reply);
    uint16_t *type = call->reply_type, *message = call->reply_message;
    size_t type_length = call->reply_type_length, message_length = call->reply_message_length;
    call->reply_type = call->reply_message = NULL;
    call->request_args = NULL;
    call->request_count = 0;
    pthread_mutex_unlock(&call->lock);

    for (size_t i = 0; args && i < argc; i++) hvalue_clear(&args[i]);
    free(args);

    JSValueRef result = JSValueMakeUndefined(ctx);
    if (kind == REPLY_VALUE) {
        result = from_hvalue(ctx, &reply);
    } else if (kind == REPLY_JS_ERROR) {
        *exception = make_error(ctx, type, type_length, message, message_length);
    } else {
        // As QuickJS: scripts see an InternalError; if it escapes, the caller gets the Java exception itself.
        static const uint16_t text[] = {'J', 'a', 'v', 'a', ' ', 'E', 'x', 'c', 'e', 'p', 't', 'i', 'o', 'n'};
        JSObjectRef error = make_error(ctx, NULL, 0, text, sizeof text / sizeof text[0]);
        JSStringRef name = JSStringCreateWithUTF8CString("name");
        JSStringRef internal = JSStringCreateWithUTF8CString("InternalError");
        JSObjectSetProperty(ctx, error, name, JSValueMakeString(ctx, internal), kJSPropertyAttributeDontEnum, NULL);
        JSStringRelease(internal);
        JSStringRelease(name);
        if (call->host_error) JSValueUnprotect(ctx, call->host_error);
        JSValueProtect(ctx, error);
        call->host_error = error;
        *exception = error;
    }
    hvalue_clear(&reply);
    free(type);
    free(message);
    return result;
}

/// The message QuickJS reports for a thrown value: its `message`, else the value itself.
static void thrown_message(JSContextRef ctx, JSValueRef thrown, uint16_t **chars, size_t *length) {
    if (JSValueIsObject(ctx, thrown)) {
        JSObjectRef object = JSValueToObject(ctx, thrown, NULL);
        JSStringRef name = JSStringCreateWithUTF8CString("message");
        JSValueRef message = object ? JSObjectGetProperty(ctx, object, name, NULL) : NULL;
        JSStringRelease(name);
        if (message && !JSValueIsUndefined(ctx, message)) {
            js_string_of(ctx, message, chars, length);
            return;
        }
    }
    js_string_of(ctx, thrown, chars, length);
}

static void *run_script(void *argument) {
    JsCall *call = argument;
    HaruJs *js = call->js;
    JSContextRef ctx = js->context;
    JsCall *previous = js->current;
    js->current = call;
    JSValueRef exception = NULL;
    if (call->kind == CALL_COMPILE) {
        if (!JSCheckScriptSyntax(ctx, call->script, call->url, 1, &exception) && exception) {
            call->outcome = OUTCOME_JS_ERROR;
            thrown_message(ctx, exception, &call->error, &call->error_length);
        }
    } else {
        JSValueRef value = JSEvaluateScript(ctx, call->script, NULL, call->url, 1, &exception);
        if (exception) {
            if (call->host_error && JSValueIsStrictEqual(ctx, exception, call->host_error)) {
                call->outcome = OUTCOME_THROWABLE;
            } else {
                call->outcome = OUTCOME_JS_ERROR;
            }
            thrown_message(ctx, exception, &call->error, &call->error_length);
        } else if (!to_hvalue(ctx, value ? value : JSValueMakeUndefined(ctx), 0, &call->result, &call->error, &call->error_length)) {
            call->outcome = OUTCOME_JS_ERROR;
        }
    }
    if (call->host_error) {
        JSValueUnprotect(ctx, call->host_error);
        call->host_error = NULL;
    }
    js->current = previous;
    pthread_mutex_lock(&call->lock);
    call->state = STATE_DONE;
    pthread_cond_broadcast(&call->cond);
    pthread_mutex_unlock(&call->lock);
    return NULL;
}

// MARK: Calling thread side

static jstring java_string(JNIEnv *env, const uint16_t *chars, size_t length) {
    static const jchar empty = 0;
    return (*env)->NewString(env, chars ? (const jchar *)chars : &empty, (jsize)length);
}

static jobject java_of(JNIEnv *env, const HValue *value) {
    switch (value->kind) {
    case HV_BOOL:
        return (*env)->CallStaticObjectMethod(env, boolean_class, boolean_value_of, (jboolean)value->boolean);
    case HV_NUMBER:
        return (*env)->CallStaticObjectMethod(env, js_values_class, js_values_number, (jdouble)value->number);
    case HV_STRING:
        return java_string(env, value->chars, value->length);
    case HV_UNSUPPORTED: {
        jstring description = java_string(env, value->chars, value->length);
        jobject result = (*env)->NewObject(env, unsupported_class, unsupported_init, description);
        (*env)->DeleteLocalRef(env, description);
        return result;
    }
    case HV_ARRAY: {
        jobjectArray array = (*env)->NewObjectArray(env, (jsize)value->count, object_class, NULL);
        if (!array) return NULL;
        for (size_t i = 0; i < value->count; i++) {
            jobject item = java_of(env, &value->items[i]);
            if ((*env)->ExceptionCheck(env)) return array;
            (*env)->SetObjectArrayElement(env, array, (jsize)i, item);
            if (item) (*env)->DeleteLocalRef(env, item);
        }
        return array;
    }
    default:
        return NULL;
    }
}

/// A host method's result for scripts: null, undefined, Boolean, Number, String, Character and arrays of those.
static void hvalue_of_java(JNIEnv *env, jobject object, HValue *out, int depth) {
    memset(out, 0, sizeof *out);
    if (!object) {
        out->kind = HV_NULL;
        return;
    }
    jobject undefined = (*env)->GetStaticObjectField(env, js_values_class, js_values_undefined);
    bool is_undefined = undefined && (*env)->IsSameObject(env, object, undefined);
    if (undefined) (*env)->DeleteLocalRef(env, undefined);
    if (is_undefined) {
        out->kind = HV_UNDEFINED;
    } else if ((*env)->IsInstanceOf(env, object, boolean_class)) {
        out->kind = HV_BOOL;
        out->boolean = (*env)->CallBooleanMethod(env, object, boolean_value);
    } else if ((*env)->IsInstanceOf(env, object, integer_class)) {
        out->kind = HV_NUMBER;
        out->number = (*env)->CallIntMethod(env, object, integer_value);
    } else if ((*env)->IsInstanceOf(env, object, number_class)) {
        out->kind = HV_NUMBER;
        out->number = (*env)->CallDoubleMethod(env, object, number_double_value);
    } else if ((*env)->IsInstanceOf(env, object, string_class)) {
        jsize length = (*env)->GetStringLength(env, object);
        out->kind = HV_STRING;
        out->chars = malloc(((size_t)length ? (size_t)length : 1) * sizeof(uint16_t));
        if (out->chars) {
            (*env)->GetStringRegion(env, object, 0, length, (jchar *)out->chars);
            out->length = (size_t)length;
        }
    } else if ((*env)->IsInstanceOf(env, object, character_class)) {
        out->kind = HV_STRING;
        out->chars = malloc(sizeof(uint16_t));
        if (out->chars) {
            out->chars[0] = (*env)->CallCharMethod(env, object, character_value);
            out->length = 1;
        }
    } else {
        jobjectArray array = (*env)->IsInstanceOf(env, object, object_array_class)
            ? (jobjectArray)(*env)->NewLocalRef(env, object)
            : (jobjectArray)(*env)->CallStaticObjectMethod(env, js_values_class, js_values_boxed_array, object);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (!array || depth >= MAX_DEPTH) {
            out->kind = HV_UNDEFINED;
            if (array) (*env)->DeleteLocalRef(env, array);
            return;
        }
        jsize count = (*env)->GetArrayLength(env, array);
        out->kind = HV_ARRAY;
        out->items = calloc(count ? (size_t)count : 1, sizeof(HValue));
        if (out->items) {
            out->count = (size_t)count;
            for (jsize i = 0; i < count; i++) {
                jobject item = (*env)->GetObjectArrayElement(env, array, i);
                hvalue_of_java(env, item, &out->items[i], depth + 1);
                if (item) (*env)->DeleteLocalRef(env, item);
            }
        }
        (*env)->DeleteLocalRef(env, array);
    }
}

static void copy_java_string(JNIEnv *env, jstring string, uint16_t **chars, size_t *length) {
    *chars = NULL;
    *length = 0;
    if (!string) return;
    jsize count = (*env)->GetStringLength(env, string);
    *chars = malloc(((size_t)count ? (size_t)count : 1) * sizeof(uint16_t));
    if (*chars) {
        (*env)->GetStringRegion(env, string, 0, count, (jchar *)*chars);
        *length = (size_t)count;
    }
}

static void serve_host_call(JNIEnv *env, jobject engine, JsCall *call) {
    if ((*env)->PushLocalFrame(env, 64) != 0) {
        (*env)->ExceptionClear(env);
        call->reply_kind = REPLY_VALUE;
        call->reply.kind = HV_UNDEFINED;
        return;
    }
    jobjectArray args = (*env)->NewObjectArray(env, (jsize)call->request_count, object_class, NULL);
    for (size_t i = 0; args && i < call->request_count; i++) {
        jobject item = java_of(env, &call->request_args[i]);
        (*env)->SetObjectArrayElement(env, args, (jsize)i, item);
        if (item) (*env)->DeleteLocalRef(env, item);
    }
    jobject result = NULL;
    if (!(*env)->ExceptionCheck(env)) {
        result = (*env)->CallStaticObjectMethod(env, native_js_class, invoke_host, engine, (jint)call->request_id, (jint)call->request_method, args);
    }
    jthrowable thrown = (*env)->ExceptionOccurred(env);
    if (thrown) {
        (*env)->ExceptionClear(env);
        if ((*env)->IsInstanceOf(env, thrown, js_error_class)) {
            jstring type = (*env)->CallObjectMethod(env, thrown, js_error_type);
            jstring message = (*env)->CallObjectMethod(env, thrown, throwable_message);
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            copy_java_string(env, type, &call->reply_type, &call->reply_type_length);
            copy_java_string(env, message, &call->reply_message, &call->reply_message_length);
            call->reply_kind = REPLY_JS_ERROR;
        } else {
            if (call->throwable) (*env)->DeleteGlobalRef(env, call->throwable);
            call->throwable = (*env)->NewGlobalRef(env, thrown);
            call->reply_kind = REPLY_THROWABLE;
        }
    } else {
        hvalue_of_java(env, result, &call->reply, 0);
        call->reply_kind = REPLY_VALUE;
    }
    (*env)->PopLocalFrame(env, NULL);
}

static JSStringRef js_string_from_java(JNIEnv *env, jstring string) {
    if (!string) return JSStringCreateWithUTF8CString("");
    const jchar *chars = (*env)->GetStringChars(env, string, NULL);
    JSStringRef result = JSStringCreateWithCharacters(chars, (size_t)(*env)->GetStringLength(env, string));
    (*env)->ReleaseStringChars(env, string, chars);
    return result;
}

static void throw_quickjs(JNIEnv *env, const uint16_t *message, size_t length) {
    jstring text = java_string(env, message, length);
    jobject exception = NULL;
    if (quickjs_init_string) exception = (*env)->NewObject(env, quickjs_exception_class, quickjs_init_string, text, (jstring)NULL);
    else if (quickjs_init_throwable) exception = (*env)->NewObject(env, quickjs_exception_class, quickjs_init_throwable, text, (jthrowable)NULL);
    if (exception) (*env)->Throw(env, (jthrowable)exception);
    else if (!(*env)->ExceptionCheck(env)) (*env)->ThrowNew(env, illegal_state_class, "JavaScript error");
}

/// Runs `call` on a script thread, serving its host calls here; false if no thread could start.
static bool run_call(JNIEnv *env, jobject engine, JsCall *call) {
    pthread_mutex_init(&call->lock, NULL);
    pthread_cond_init(&call->cond, NULL);
    call->state = STATE_RUNNING;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, WORKER_STACK_SIZE);
    pthread_t thread;
    int started = pthread_create(&thread, &attributes, run_script, call);
    pthread_attr_destroy(&attributes);
    if (started != 0) {
        pthread_cond_destroy(&call->cond);
        pthread_mutex_destroy(&call->lock);
        return false;
    }
    pthread_mutex_lock(&call->lock);
    for (;;) {
        while (call->state == STATE_RUNNING || call->state == STATE_HOST_REPLY) pthread_cond_wait(&call->cond, &call->lock);
        if (call->state == STATE_DONE) break;
        pthread_mutex_unlock(&call->lock);
        serve_host_call(env, engine, call);
        pthread_mutex_lock(&call->lock);
        call->state = STATE_HOST_REPLY;
        pthread_cond_broadcast(&call->cond);
    }
    pthread_mutex_unlock(&call->lock);
    pthread_join(thread, NULL);
    pthread_cond_destroy(&call->cond);
    pthread_mutex_destroy(&call->lock);
    return true;
}

static void finish_call(JNIEnv *env, JsCall *call) {
    if (call->script) JSStringRelease(call->script);
    if (call->url) JSStringRelease(call->url);
    hvalue_clear(&call->result);
    hvalue_clear(&call->reply);
    free(call->error);
    free(call->reply_type);
    free(call->reply_message);
    if (call->throwable) (*env)->DeleteGlobalRef(env, call->throwable);
}

// MARK: Natives

static jint JNICALL nj_version(JNIEnv *env, jclass cls) { return 1; }

static jlong JNICALL nj_create(JNIEnv *env, jclass cls) {
    pthread_once(&class_once, create_class);
    HaruJs *js = calloc(1, sizeof *js);
    if (!js) return 0;
    js->group = JSContextGroupCreate();
    js->context = JSGlobalContextCreateInGroup(js->group, NULL);
    if (!js->context) {
        JSContextGroupRelease(js->group);
        free(js);
        return 0;
    }
    // A bare context as QuickJS gives: the ECMAScript library only.
    JSStringRef console = JSStringCreateWithUTF8CString("console");
    JSObjectDeleteProperty(js->context, JSContextGetGlobalObject(js->context), console, NULL);
    JSStringRelease(console);
    atomic_fetch_add(&live_contexts, 1);
    return (jlong)(intptr_t)js;
}

static void JNICALL nj_release(JNIEnv *env, jclass cls, jlong handle) {
    HaruJs *js = (HaruJs *)(intptr_t)handle;
    if (!js) return;
    JSGlobalContextRelease(js->context);
    JSContextGroupRelease(js->group);
    free(js);
    atomic_fetch_sub(&live_contexts, 1);
}

static jobject JNICALL nj_evaluate(JNIEnv *env, jclass cls, jlong handle, jstring script, jstring file, jobject engine) {
    HaruJs *js = (HaruJs *)(intptr_t)handle;
    if (!js) {
        (*env)->ThrowNew(env, illegal_state_class, "QuickJs is closed");
        return NULL;
    }
    JsCall call;
    memset(&call, 0, sizeof call);
    call.js = js;
    call.kind = CALL_EVALUATE;
    call.script = js_string_from_java(env, script);
    call.url = js_string_from_java(env, file);
    jobject result = NULL;
    if (!run_call(env, engine, &call)) {
        static const uint16_t text[] = {'C', 'a', 'n', 'n', 'o', 't', ' ', 's', 't', 'a', 'r', 't', ' ', 'a', ' ', 's', 'c', 'r', 'i', 'p', 't', ' ', 't', 'h', 'r', 'e', 'a', 'd'};
        throw_quickjs(env, text, sizeof text / sizeof text[0]);
    } else if (call.outcome == OUTCOME_THROWABLE && call.throwable) {
        (*env)->Throw(env, (jthrowable)call.throwable);
    } else if (call.outcome != OUTCOME_VALUE) {
        throw_quickjs(env, call.error, call.error_length);
    } else {
        result = java_of(env, &call.result);
    }
    finish_call(env, &call);
    return result;
}

static void JNICALL nj_compile(JNIEnv *env, jclass cls, jlong handle, jstring script, jstring file) {
    HaruJs *js = (HaruJs *)(intptr_t)handle;
    if (!js) {
        (*env)->ThrowNew(env, illegal_state_class, "QuickJs is closed");
        return;
    }
    JsCall call;
    memset(&call, 0, sizeof call);
    call.js = js;
    call.kind = CALL_COMPILE;
    call.script = js_string_from_java(env, script);
    call.url = js_string_from_java(env, file);
    if (!run_call(env, NULL, &call)) {
        static const uint16_t text[] = {'C', 'a', 'n', 'n', 'o', 't', ' ', 's', 't', 'a', 'r', 't', ' ', 'a', ' ', 's', 'c', 'r', 'i', 'p', 't', ' ', 't', 'h', 'r', 'e', 'a', 'd'};
        throw_quickjs(env, text, sizeof text / sizeof text[0]);
    } else if (call.outcome != OUTCOME_VALUE) {
        throw_quickjs(env, call.error, call.error_length);
    }
    finish_call(env, &call);
}

static jboolean JNICALL nj_bind(JNIEnv *env, jclass cls, jlong handle, jstring name, jint id, jobjectArray methods) {
    HaruJs *js = (HaruJs *)(intptr_t)handle;
    if (!js) return JNI_FALSE;
    pthread_once(&class_once, create_class);
    JSContextRef ctx = js->context;
    JSObjectRef global = JSContextGetGlobalObject(ctx);
    JSStringRef global_name = js_string_from_java(env, name);
    if (JSObjectHasProperty(ctx, global, global_name)) {
        JSStringRelease(global_name);
        return JNI_FALSE;
    }
    JSObjectRef target = JSObjectMake(ctx, NULL, NULL);
    jsize count = methods ? (*env)->GetArrayLength(env, methods) : 0;
    for (jsize i = 0; i < count; i++) {
        jstring method = (*env)->GetObjectArrayElement(env, methods, i);
        HostFunction *host = malloc(sizeof *host);
        if (!host) break;
        host->js = js;
        host->id = id;
        host->method = i;
        JSObjectRef function = JSObjectMake(ctx, host_function_class, host);
        JSStringRef method_name = js_string_from_java(env, method);
        JSObjectSetProperty(ctx, target, method_name, function, kJSPropertyAttributeNone, NULL);
        JSStringRelease(method_name);
        if (method) (*env)->DeleteLocalRef(env, method);
    }
    JSObjectSetProperty(ctx, global, global_name, target, kJSPropertyAttributeNone, NULL);
    JSStringRelease(global_name);
    return JNI_TRUE;
}

static jint JNICALL nj_live_contexts(JNIEnv *env, jclass cls) { return atomic_load(&live_contexts); }

static jlongArray JNICALL nj_stack_sizes(JNIEnv *env, jclass cls) {
    jlong sizes[2] = {(jlong)pthread_get_stacksize_np(pthread_self()), (jlong)WORKER_STACK_SIZE};
    jlongArray result = (*env)->NewLongArray(env, 2);
    if (result) (*env)->SetLongArrayRegion(env, result, 0, 2, sizes);
    return result;
}

// MARK: Registration

static jclass global_class(JNIEnv *env, const char *name) {
    jclass local = (*env)->FindClass(env, name);
    if (!local) {
        (*env)->ExceptionClear(env);
        return NULL;
    }
    jclass global = (*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);
    return global;
}

int haru_js_register(void *jni_env) {
    JNIEnv *env = (JNIEnv *)jni_env;
    native_js_class = global_class(env, "oneechan/host/platform/NativeJs");
    if (!native_js_class) return -1;
    object_class = global_class(env, "java/lang/Object");
    boolean_class = global_class(env, "java/lang/Boolean");
    integer_class = global_class(env, "java/lang/Integer");
    number_class = global_class(env, "java/lang/Number");
    string_class = global_class(env, "java/lang/String");
    character_class = global_class(env, "java/lang/Character");
    object_array_class = global_class(env, "[Ljava/lang/Object;");
    illegal_state_class = global_class(env, "java/lang/IllegalStateException");
    js_values_class = global_class(env, "oneechan/host/platform/JsValues");
    unsupported_class = global_class(env, "oneechan/host/platform/JsValues$Unsupported");
    js_error_class = global_class(env, "oneechan/host/platform/JsError");
    quickjs_exception_class = global_class(env, "app/cash/quickjs/QuickJsException");
    if (!object_class || !boolean_class || !integer_class || !number_class || !string_class || !character_class || !object_array_class ||
        !illegal_state_class || !js_values_class || !unsupported_class || !js_error_class || !quickjs_exception_class) return -2;

    boolean_value_of = (*env)->GetStaticMethodID(env, boolean_class, "valueOf", "(Z)Ljava/lang/Boolean;");
    boolean_value = (*env)->GetMethodID(env, boolean_class, "booleanValue", "()Z");
    integer_value = (*env)->GetMethodID(env, integer_class, "intValue", "()I");
    number_double_value = (*env)->GetMethodID(env, number_class, "doubleValue", "()D");
    character_value = (*env)->GetMethodID(env, character_class, "charValue", "()C");
    js_values_number = (*env)->GetStaticMethodID(env, js_values_class, "number", "(D)Ljava/lang/Object;");
    js_values_boxed_array = (*env)->GetStaticMethodID(env, js_values_class, "boxedArray", "(Ljava/lang/Object;)[Ljava/lang/Object;");
    js_values_undefined = (*env)->GetStaticFieldID(env, js_values_class, "UNDEFINED", "Ljava/lang/Object;");
    unsupported_init = (*env)->GetMethodID(env, unsupported_class, "<init>", "(Ljava/lang/String;)V");
    js_error_type = (*env)->GetMethodID(env, js_error_class, "getType", "()Ljava/lang/String;");
    throwable_message = (*env)->GetMethodID(env, js_error_class, "getMessage", "()Ljava/lang/String;");
    invoke_host = (*env)->GetStaticMethodID(env, native_js_class, "invokeHost", "(Ljava/lang/Object;II[Ljava/lang/Object;)Ljava/lang/Object;");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    quickjs_init_string = (*env)->GetMethodID(env, quickjs_exception_class, "<init>", "(Ljava/lang/String;Ljava/lang/String;)V");
    if (!quickjs_init_string) {
        (*env)->ExceptionClear(env);
        quickjs_init_throwable = (*env)->GetMethodID(env, quickjs_exception_class, "<init>", "(Ljava/lang/String;Ljava/lang/Throwable;)V");
        if (!quickjs_init_throwable) (*env)->ExceptionClear(env);
    }
    if (!boolean_value_of || !boolean_value || !integer_value || !number_double_value || !character_value || !js_values_number ||
        !js_values_boxed_array || !js_values_undefined || !unsupported_init || !js_error_type || !throwable_message || !invoke_host ||
        (!quickjs_init_string && !quickjs_init_throwable)) return -3;

    JNINativeMethod natives[] = {
        {"version", "()I", (void *)nj_version},
        {"create", "()J", (void *)nj_create},
        {"release", "(J)V", (void *)nj_release},
        {"evaluate", "(JLjava/lang/String;Ljava/lang/String;Ljava/lang/Object;)Ljava/lang/Object;", (void *)nj_evaluate},
        {"compile", "(JLjava/lang/String;Ljava/lang/String;)V", (void *)nj_compile},
        {"bind", "(JLjava/lang/String;I[Ljava/lang/String;)Z", (void *)nj_bind},
        {"liveContexts", "()I", (void *)nj_live_contexts},
        {"stackSizes", "()[J", (void *)nj_stack_sizes},
    };
    if ((*env)->RegisterNatives(env, native_js_class, natives, (jint)(sizeof natives / sizeof natives[0])) != 0) {
        (*env)->ExceptionClear(env);
        return -4;
    }
    return 0;
}

#else

int haru_js_register(void *jni_env) { return -1; }

#endif
