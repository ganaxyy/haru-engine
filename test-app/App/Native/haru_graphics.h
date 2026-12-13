#ifndef HARU_GRAPHICS_H
#define HARU_GRAPHICS_H

/// Registers the CoreGraphics/ImageIO/CoreText natives of oneechan.host.platform.NativeGraphics.
/// `jni_env` is a JNIEnv*. Returns 0, or a negative value when the class or natives don't match
/// (the host then falls back to its other graphics backend).
int haru_graphics_register(void *jni_env);

#endif
