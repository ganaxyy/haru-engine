#ifndef HARU_JS_H
#define HARU_JS_H

/// Registers the JavaScriptCore natives of oneechan.host.platform.NativeJs. `jni_env` is a JNIEnv*.
/// Returns 0, or a negative value when the host's classes don't match (scripts then run on Rhino).
int haru_js_register(void *jni_env);

#endif
