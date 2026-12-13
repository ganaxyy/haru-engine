// android.graphics for extensions, on CoreGraphics, ImageIO and CoreText: the natives of the host's
// oneechan.host.platform.NativeGraphics (see NativeGraphicsBackend.kt in oneechan-runtime). Without
// them the host falls back to AWT, which iOS doesn't have, so extensions that decode or redraw
// images (descrambled pages, stitched strips) would fail.
//
// A handle is a HaruBitmap*. Every format is held as 8-bit RGBA, premultiplied, rows top to bottom;
// RGB_565, ALPHA_8 and RGBA_F16 are converted only where raw memory crosses to Java.
#include "haru_graphics.h"

#if __has_include(<jni.h>)

#include <jni.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { FORMAT_ARGB_8888 = 0, FORMAT_RGB_565 = 1, FORMAT_ALPHA_8 = 2, FORMAT_RGBA_F16 = 3 };
enum { ENCODE_JPEG = 0, ENCODE_PNG = 1, ENCODE_WEBP_LOSSY = 2, ENCODE_WEBP_LOSSLESS = 3 };
enum { PAINT_COLOR = 0, PAINT_FLAGS = 1, PAINT_STYLE = 2, PAINT_CAP = 3, PAINT_JOIN = 4, PAINT_BLEND = 5 };
enum { FLAG_ANTI_ALIAS = 1, FLAG_FILTER_BITMAP = 2 };
enum { STYLE_FILL = 0, STYLE_STROKE = 1, STYLE_FILL_AND_STROKE = 2 };
#define CLIP_STRIDE 11

typedef struct {
    int width;
    int height;
    int format;
    uint8_t *pixels;
    CGContextRef context;
} HaruBitmap;

static CGColorSpaceRef rgb_space(void) {
    static CGColorSpaceRef space;
    if (!space) space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return space;
}

static const uint32_t BITMAP_INFO = (uint32_t)kCGImageAlphaPremultipliedLast | (uint32_t)kCGBitmapByteOrder32Big;

static HaruBitmap *bitmap_create(int width, int height, int format) {
    if (width <= 0 || height <= 0 || (int64_t)width * height > 400000000) return NULL;
    HaruBitmap *bitmap = calloc(1, sizeof *bitmap);
    if (!bitmap) return NULL;
    bitmap->pixels = calloc((size_t)width * (size_t)height, 4);
    if (!bitmap->pixels) {
        free(bitmap);
        return NULL;
    }
    bitmap->context = CGBitmapContextCreate(bitmap->pixels, (size_t)width, (size_t)height, 8, (size_t)width * 4, rgb_space(), BITMAP_INFO);
    if (!bitmap->context) {
        free(bitmap->pixels);
        free(bitmap);
        return NULL;
    }
    bitmap->width = width;
    bitmap->height = height;
    bitmap->format = format;
    if (format == FORMAT_RGB_565) {
        // Opaque: start black, as Android's RGB_565 bitmaps do.
        for (size_t i = 0; i < (size_t)width * (size_t)height; i++) bitmap->pixels[i * 4 + 3] = 255;
    }
    return bitmap;
}

static void bitmap_free(HaruBitmap *bitmap) {
    if (!bitmap) return;
    if (bitmap->context) CGContextRelease(bitmap->context);
    free(bitmap->pixels);
    free(bitmap);
}

static inline HaruBitmap *handle_bitmap(jlong handle) { return (HaruBitmap *)(intptr_t)handle; }

// Top-left origin, y down, as on Android.
static void begin_android_space(HaruBitmap *bitmap) {
    CGContextSaveGState(bitmap->context);
    CGContextTranslateCTM(bitmap->context, 0, bitmap->height);
    CGContextScaleCTM(bitmap->context, 1, -1);
}

static CGAffineTransform affine(const float *m) {
    return CGAffineTransformMake(m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void apply_clips(HaruBitmap *bitmap, const float *clips, int count) {
    for (int i = 0; i < count; i++) {
        const float *clip = clips + i * CLIP_STRIDE;
        CGAffineTransform transform = affine(clip);
        CGRect rect = CGRectMake(clip[6], clip[7], clip[8] - clip[6], clip[9] - clip[7]);
        CGMutablePathRef path = CGPathCreateMutable();
        if (clip[10] != 0) {
            // Difference: everything but the rect.
            CGPathAddRect(path, NULL, CGRectMake(-1e6, -1e6, 2e6 + bitmap->width, 2e6 + bitmap->height));
            CGPathAddRect(path, &transform, rect);
            CGContextAddPath(bitmap->context, path);
            CGContextEOClip(bitmap->context);
        } else {
            CGPathAddRect(path, &transform, rect);
            CGContextAddPath(bitmap->context, path);
            CGContextClip(bitmap->context);
        }
        CGPathRelease(path);
    }
}

static CGBlendMode blend_mode(int mode, bool *skip) {
    *skip = false;
    switch (mode) {
    case 0: return kCGBlendModeClear;
    case 1: return kCGBlendModeCopy;
    case 2: *skip = true; return kCGBlendModeNormal;
    case 3: return kCGBlendModeNormal;
    case 4: return kCGBlendModeDestinationOver;
    case 5: return kCGBlendModeSourceIn;
    case 6: return kCGBlendModeDestinationIn;
    case 7: return kCGBlendModeSourceOut;
    case 8: return kCGBlendModeDestinationOut;
    case 9: return kCGBlendModeSourceAtop;
    case 10: return kCGBlendModeDestinationAtop;
    case 11: return kCGBlendModeXOR;
    case 12: return kCGBlendModePlusLighter;
    case 13: return kCGBlendModeMultiply;
    case 14: return kCGBlendModeScreen;
    case 15: return kCGBlendModeOverlay;
    case 16: return kCGBlendModeDarken;
    case 17: return kCGBlendModeLighten;
    case 18: return kCGBlendModeColorDodge;
    case 19: return kCGBlendModeColorBurn;
    case 20: return kCGBlendModeHardLight;
    case 21: return kCGBlendModeSoftLight;
    case 22: return kCGBlendModeDifference;
    case 23: return kCGBlendModeExclusion;
    case 24: return kCGBlendModeMultiply;
    case 25: return kCGBlendModeHue;
    case 26: return kCGBlendModeSaturation;
    case 27: return kCGBlendModeColor;
    case 28: return kCGBlendModeLuminosity;
    default: return kCGBlendModeNormal;
    }
}

static void set_color(CGContextRef context, uint32_t argb, bool fill) {
    CGFloat components[4] = {
        ((argb >> 16) & 0xff) / 255.0, ((argb >> 8) & 0xff) / 255.0, (argb & 0xff) / 255.0, ((argb >> 24) & 0xff) / 255.0,
    };
    CGColorRef color = CGColorCreate(rgb_space(), components);
    if (fill) CGContextSetFillColorWithColor(context, color); else CGContextSetStrokeColorWithColor(context, color);
    CGColorRelease(color);
}

static void apply_paint(CGContextRef context, const jint *ints, const jfloat *floats) {
    CGContextSetShouldAntialias(context, (ints[PAINT_FLAGS] & FLAG_ANTI_ALIAS) != 0);
    set_color(context, (uint32_t)ints[PAINT_COLOR], true);
    set_color(context, (uint32_t)ints[PAINT_COLOR], false);
    CGFloat width = floats[0];
    CGContextSetLineWidth(context, width > 0 ? width : 1); // Android's hairline is one pixel wide
    CGContextSetLineCap(context, ints[PAINT_CAP] == 1 ? kCGLineCapRound : ints[PAINT_CAP] == 2 ? kCGLineCapSquare : kCGLineCapButt);
    CGContextSetLineJoin(context, ints[PAINT_JOIN] == 1 ? kCGLineJoinRound : ints[PAINT_JOIN] == 2 ? kCGLineJoinBevel : kCGLineJoinMiter);
    CGContextSetMiterLimit(context, floats[1]);
}

// MARK: Pixel conversions

static inline uint32_t unpremultiplied_argb(const uint8_t *p) {
    uint32_t a = p[3];
    if (a == 0) return 0;
    uint32_t r = p[0], g = p[1], b = p[2];
    if (a != 255) {
        r = (r * 255 + a / 2) / a; if (r > 255) r = 255;
        g = (g * 255 + a / 2) / a; if (g > 255) g = 255;
        b = (b * 255 + a / 2) / a; if (b > 255) b = 255;
    }
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline uint32_t mul255(uint32_t a, uint32_t b) {
    uint32_t p = a * b + 128;
    return (p + (p >> 8)) >> 8;
}

static inline uint8_t expand5(uint32_t v) { v >>= 3; return (uint8_t)((v << 3) | (v >> 2)); }
static inline uint8_t expand6(uint32_t v) { v >>= 2; return (uint8_t)((v << 2) | (v >> 4)); }

static inline void store_premultiplied(uint8_t *p, uint32_t argb, int format) {
    uint32_t a = argb >> 24, r = (argb >> 16) & 0xff, g = (argb >> 8) & 0xff, b = argb & 0xff;
    if (format == FORMAT_RGB_565) {
        a = 255;
        r = expand5(r); g = expand6(g); b = expand5(b);
    } else if (format == FORMAT_ALPHA_8) {
        r = g = b = 0;
    }
    if (a != 255) {
        r = mul255(r, a); g = mul255(g, a); b = mul255(b, a);
    }
    p[0] = (uint8_t)r; p[1] = (uint8_t)g; p[2] = (uint8_t)b; p[3] = (uint8_t)a;
}

/// After drawing: what the bitmap's format can hold (565 quantized and opaque, ALPHA_8 alpha only).
static void conform_to_format(HaruBitmap *bitmap) {
    size_t count = (size_t)bitmap->width * (size_t)bitmap->height;
    uint8_t *p = bitmap->pixels;
    if (bitmap->format == FORMAT_RGB_565) {
        for (size_t i = 0; i < count; i++, p += 4) {
            uint32_t argb = unpremultiplied_argb(p);
            p[0] = expand5((argb >> 16) & 0xff); p[1] = expand6((argb >> 8) & 0xff); p[2] = expand5(argb & 0xff); p[3] = 255;
        }
    } else if (bitmap->format == FORMAT_ALPHA_8) {
        for (size_t i = 0; i < count; i++, p += 4) p[0] = p[1] = p[2] = 0;
    }
}

static uint16_t half_from_float(float value) {
    uint32_t bits;
    memcpy(&bits, &value, 4);
    uint32_t sign = (bits >> 16) & 0x8000;
    int32_t exponent = (int32_t)((bits >> 23) & 0xff) - 127 + 15;
    uint32_t mantissa = bits & 0x7fffff;
    if (exponent <= 0) return (uint16_t)sign;
    if (exponent >= 31) return (uint16_t)(sign | 0x7c00);
    return (uint16_t)(sign | ((uint32_t)exponent << 10) | (mantissa >> 13));
}

static float float_from_half(uint16_t half) {
    uint32_t sign = (uint32_t)(half & 0x8000) << 16;
    uint32_t exponent = (half >> 10) & 0x1f;
    uint32_t mantissa = half & 0x3ff;
    uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            exponent = 127 - 15 + 1;
            while (!(mantissa & 0x400)) { mantissa <<= 1; exponent--; }
            mantissa &= 0x3ff;
            bits = sign | (exponent << 23) | (mantissa << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000 | (mantissa << 13);
    } else {
        bits = sign | ((exponent - 15 + 127) << 23) | (mantissa << 13);
    }
    float value;
    memcpy(&value, &bits, 4);
    return value;
}

static int bytes_per_pixel(int format) {
    switch (format) {
    case FORMAT_RGB_565: return 2;
    case FORMAT_ALPHA_8: return 1;
    case FORMAT_RGBA_F16: return 8;
    default: return 4;
    }
}

// MARK: Natives

static jint JNICALL ng_version(JNIEnv *env, jclass cls) { return 1; }

static jlong JNICALL ng_create(JNIEnv *env, jclass cls, jint width, jint height, jint format) {
    return (jlong)(intptr_t)bitmap_create(width, height, format);
}

static void JNICALL ng_free(JNIEnv *env, jclass cls, jlong handle) { bitmap_free(handle_bitmap(handle)); }

static CGImageSourceRef image_source(JNIEnv *env, jbyteArray data, jint offset, jint length) {
    if (!data || length <= 0) return NULL;
    jbyte *bytes = (*env)->GetByteArrayElements(env, data, NULL);
    if (!bytes) return NULL;
    CFDataRef cfdata = CFDataCreate(NULL, (const UInt8 *)bytes + offset, length);
    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    if (!cfdata) return NULL;
    const void *keys[] = {kCGImageSourceShouldCache};
    const void *values[] = {kCFBooleanFalse};
    CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CGImageSourceRef source = CGImageSourceCreateWithData(cfdata, options);
    CFRelease(options);
    CFRelease(cfdata);
    return source;
}

static int dictionary_int(CFDictionaryRef dictionary, CFStringRef key, int fallback) {
    CFNumberRef number = dictionary ? CFDictionaryGetValue(dictionary, key) : NULL;
    int value = fallback;
    if (number && CFGetTypeID(number) == CFNumberGetTypeID()) CFNumberGetValue(number, kCFNumberIntType, &value);
    return value;
}

static const char *mime_for(CFStringRef type) {
    if (!type) return NULL;
    struct { CFStringRef uti; const char *mime; } table[] = {
        {CFSTR("public.jpeg"), "image/jpeg"}, {CFSTR("public.png"), "image/png"},
        {CFSTR("org.webmproject.webp"), "image/webp"}, {CFSTR("com.compuserve.gif"), "image/gif"},
        {CFSTR("public.heic"), "image/heif"}, {CFSTR("public.heif"), "image/heif"},
        {CFSTR("public.avif"), "image/avif"}, {CFSTR("com.microsoft.bmp"), "image/bmp"},
        {CFSTR("com.microsoft.ico"), "image/x-icon"}, {CFSTR("public.tiff"), "image/tiff"},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (CFStringCompare(type, table[i].uti, 0) == kCFCompareEqualTo) return table[i].mime;
    }
    return NULL;
}

static jstring JNICALL ng_probe(JNIEnv *env, jclass cls, jbyteArray data, jint offset, jint length, jintArray info) {
    CGImageSourceRef source = image_source(env, data, offset, length);
    if (!source) return NULL;
    jstring result = NULL;
    if (CGImageSourceGetCount(source) > 0) {
        CFDictionaryRef properties = CGImageSourceCopyPropertiesAtIndex(source, 0, NULL);
        int width = dictionary_int(properties, kCGImagePropertyPixelWidth, 0);
        int height = dictionary_int(properties, kCGImagePropertyPixelHeight, 0);
        int orientation = dictionary_int(properties, kCGImagePropertyOrientation, 1);
        CFBooleanRef alpha = properties ? CFDictionaryGetValue(properties, kCGImagePropertyHasAlpha) : NULL;
        jint values[4] = {width, height, (alpha && CFBooleanGetValue(alpha)) ? 1 : 0, orientation};
        if (info) (*env)->SetIntArrayRegion(env, info, 0, 4, values);
        const char *mime = mime_for(CGImageSourceGetType(source));
        if (width > 0 && height > 0) result = (*env)->NewStringUTF(env, mime ? mime : "image/*");
        if (properties) CFRelease(properties);
    }
    CFRelease(source);
    return result;
}

static jlong JNICALL ng_decode(JNIEnv *env, jclass cls, jbyteArray data, jint offset, jint length, jint width, jint height,
                               jint sample_size, jint format, jboolean orient) {
    CGImageSourceRef source = image_source(env, data, offset, length);
    if (!source) return 0;
    CGImageRef image = NULL;
    if (CGImageSourceGetCount(source) > 0) {
        CFDictionaryRef properties = CGImageSourceCopyPropertiesAtIndex(source, 0, NULL);
        int raw_width = dictionary_int(properties, kCGImagePropertyPixelWidth, width);
        int raw_height = dictionary_int(properties, kCGImagePropertyPixelHeight, height);
        int orientation = dictionary_int(properties, kCGImagePropertyOrientation, 1);
        if (properties) CFRelease(properties);
        bool rotate = orient && orientation != 1;
        if (rotate || sample_size > 1) {
            // Shrink while decoding (and apply the orientation) through the thumbnail path.
            int longest = raw_width > raw_height ? raw_width : raw_height;
            int target = sample_size > 1 ? (longest + sample_size - 1) / sample_size : longest;
            int wanted = width > height ? width : height;
            if (target < wanted) target = wanted;
            CFNumberRef size = CFNumberCreate(NULL, kCFNumberIntType, &target);
            const void *keys[] = {kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform, kCGImageSourceThumbnailMaxPixelSize, kCGImageSourceShouldCacheImmediately};
            const void *values[] = {kCFBooleanTrue, rotate ? kCFBooleanTrue : kCFBooleanFalse, size, kCFBooleanTrue};
            CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            image = CGImageSourceCreateThumbnailAtIndex(source, 0, options);
            CFRelease(options);
            CFRelease(size);
        }
        if (!image) image = CGImageSourceCreateImageAtIndex(source, 0, NULL);
    }
    CFRelease(source);
    if (!image) return 0;
    HaruBitmap *bitmap = bitmap_create(width, height, format);
    if (!bitmap) {
        CGImageRelease(image);
        return 0;
    }
    CGContextSetInterpolationQuality(bitmap->context, kCGInterpolationHigh);
    CGContextSetBlendMode(bitmap->context, format == FORMAT_RGB_565 ? kCGBlendModeNormal : kCGBlendModeCopy);
    CGContextDrawImage(bitmap->context, CGRectMake(0, 0, width, height), image);
    CGImageRelease(image);
    conform_to_format(bitmap);
    return (jlong)(intptr_t)bitmap;
}

static void JNICALL ng_get_pixels(JNIEnv *env, jclass cls, jlong handle, jintArray dst, jint offset, jint stride, jint x, jint y, jint width, jint height) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap || width <= 0 || height <= 0) return;
    jint *out = (*env)->GetPrimitiveArrayCritical(env, dst, NULL);
    if (!out) return;
    for (int row = 0; row < height; row++) {
        const uint8_t *src = bitmap->pixels + ((size_t)(y + row) * (size_t)bitmap->width + (size_t)x) * 4;
        jint *line = out + offset + (ptrdiff_t)row * stride;
        for (int col = 0; col < width; col++) line[col] = (jint)unpremultiplied_argb(src + col * 4);
    }
    (*env)->ReleasePrimitiveArrayCritical(env, dst, out, 0);
}

static void JNICALL ng_set_pixels(JNIEnv *env, jclass cls, jlong handle, jintArray src, jint offset, jint stride, jint x, jint y, jint width, jint height) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap || width <= 0 || height <= 0) return;
    jint *in = (*env)->GetPrimitiveArrayCritical(env, src, NULL);
    if (!in) return;
    for (int row = 0; row < height; row++) {
        uint8_t *dst = bitmap->pixels + ((size_t)(y + row) * (size_t)bitmap->width + (size_t)x) * 4;
        const jint *line = in + offset + (ptrdiff_t)row * stride;
        for (int col = 0; col < width; col++) store_premultiplied(dst + col * 4, (uint32_t)line[col], bitmap->format);
    }
    (*env)->ReleasePrimitiveArrayCritical(env, src, in, JNI_ABORT);
}

static void JNICALL ng_read_raw(JNIEnv *env, jclass cls, jlong handle, jbyteArray dst, jint offset) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap) return;
    size_t count = (size_t)bitmap->width * (size_t)bitmap->height;
    uint8_t *out = (*env)->GetPrimitiveArrayCritical(env, dst, NULL);
    if (!out) return;
    out += offset;
    const uint8_t *p = bitmap->pixels;
    switch (bitmap->format) {
    case FORMAT_RGB_565:
        for (size_t i = 0; i < count; i++, p += 4) {
            uint16_t v = (uint16_t)(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
            out[i * 2] = (uint8_t)(v & 0xff);
            out[i * 2 + 1] = (uint8_t)(v >> 8);
        }
        break;
    case FORMAT_ALPHA_8:
        for (size_t i = 0; i < count; i++, p += 4) out[i] = p[3];
        break;
    case FORMAT_RGBA_F16:
        for (size_t i = 0; i < count; i++, p += 4) {
            for (int c = 0; c < 4; c++) {
                uint16_t h = half_from_float(p[c] / 255.0f);
                out[i * 8 + c * 2] = (uint8_t)(h & 0xff);
                out[i * 8 + c * 2 + 1] = (uint8_t)(h >> 8);
            }
        }
        break;
    default:
        memcpy(out, p, count * 4);
    }
    (*env)->ReleasePrimitiveArrayCritical(env, dst, out - offset, 0);
}

static void JNICALL ng_write_raw(JNIEnv *env, jclass cls, jlong handle, jbyteArray src, jint offset) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap) return;
    size_t count = (size_t)bitmap->width * (size_t)bitmap->height;
    uint8_t *in = (*env)->GetPrimitiveArrayCritical(env, src, NULL);
    if (!in) return;
    const uint8_t *s = in + offset;
    uint8_t *p = bitmap->pixels;
    switch (bitmap->format) {
    case FORMAT_RGB_565:
        for (size_t i = 0; i < count; i++, p += 4) {
            uint16_t v = (uint16_t)(s[i * 2] | (s[i * 2 + 1] << 8));
            uint32_t r5 = (v >> 11) & 0x1f, g6 = (v >> 5) & 0x3f, b5 = v & 0x1f;
            p[0] = (uint8_t)((r5 << 3) | (r5 >> 2));
            p[1] = (uint8_t)((g6 << 2) | (g6 >> 4));
            p[2] = (uint8_t)((b5 << 3) | (b5 >> 2));
            p[3] = 255;
        }
        break;
    case FORMAT_ALPHA_8:
        for (size_t i = 0; i < count; i++, p += 4) { p[0] = p[1] = p[2] = 0; p[3] = s[i]; }
        break;
    case FORMAT_RGBA_F16:
        for (size_t i = 0; i < count; i++, p += 4) {
            for (int c = 0; c < 4; c++) {
                float f = float_from_half((uint16_t)(s[i * 8 + c * 2] | (s[i * 8 + c * 2 + 1] << 8)));
                if (f < 0) f = 0;
                if (f > 1) f = 1;
                p[c] = (uint8_t)lroundf(f * 255);
            }
        }
        break;
    default:
        memcpy(p, s, count * 4);
    }
    (*env)->ReleasePrimitiveArrayCritical(env, src, in, JNI_ABORT);
}

static jbyteArray JNICALL ng_encode(JNIEnv *env, jclass cls, jlong handle, jint format, jint quality) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap) return NULL;
    CGImageRef image = CGBitmapContextCreateImage(bitmap->context);
    if (!image) return NULL;
    CFStringRef types[] = {CFSTR("public.jpeg"), CFSTR("public.png"), CFSTR("org.webmproject.webp"), CFSTR("org.webmproject.webp")};
    CFStringRef fallbacks[] = {CFSTR("public.jpeg"), CFSTR("public.png"), CFSTR("public.jpeg"), CFSTR("public.png")};
    int index = (format >= 0 && format <= 3) ? format : 1;
    CFMutableDataRef out = CFDataCreateMutable(NULL, 0);
    CGImageDestinationRef destination = CGImageDestinationCreateWithData(out, types[index], 1, NULL);
    // ImageIO may not write WebP; JPEG or PNG bytes are what extensions pass on anyway.
    if (!destination) destination = CGImageDestinationCreateWithData(out, fallbacks[index], 1, NULL);
    jbyteArray result = NULL;
    if (destination) {
        float q = (index == ENCODE_PNG || index == ENCODE_WEBP_LOSSLESS) ? 1.0f : (quality < 0 ? 0 : quality > 100 ? 100 : quality) / 100.0f;
        CFNumberRef level = CFNumberCreate(NULL, kCFNumberFloatType, &q);
        const void *keys[] = {kCGImageDestinationLossyCompressionQuality};
        const void *values[] = {level};
        CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CGImageDestinationAddImage(destination, image, options);
        if (CGImageDestinationFinalize(destination)) {
            CFIndex length = CFDataGetLength(out);
            result = (*env)->NewByteArray(env, (jsize)length);
            if (result) (*env)->SetByteArrayRegion(env, result, 0, (jsize)length, (const jbyte *)CFDataGetBytePtr(out));
        }
        CFRelease(options);
        CFRelease(level);
        CFRelease(destination);
    }
    CFRelease(out);
    CGImageRelease(image);
    return result;
}

/// A copy of `src`'s rect with Android's 4x5 color matrix applied (0..255 translations).
static CGImageRef filtered_image(HaruBitmap *src, CGRect rect, const float *matrix) {
    int width = (int)rect.size.width, height = (int)rect.size.height;
    HaruBitmap *copy = bitmap_create(width, height, FORMAT_ARGB_8888);
    if (!copy) return NULL;
    for (int row = 0; row < height; row++) {
        const uint8_t *in = src->pixels + ((size_t)(rect.origin.y + row) * (size_t)src->width + (size_t)rect.origin.x) * 4;
        uint8_t *out = copy->pixels + (size_t)row * (size_t)width * 4;
        for (int col = 0; col < width; col++) {
            uint32_t argb = unpremultiplied_argb(in + col * 4);
            float c[4] = {(float)((argb >> 16) & 0xff), (float)((argb >> 8) & 0xff), (float)(argb & 0xff), (float)(argb >> 24)};
            float result[4];
            for (int k = 0; k < 4; k++) {
                const float *m = matrix + k * 5;
                float v = m[0] * c[0] + m[1] * c[1] + m[2] * c[2] + m[3] * c[3] + m[4];
                result[k] = v < 0 ? 0 : v > 255 ? 255 : v;
            }
            uint32_t mapped = ((uint32_t)lroundf(result[3]) << 24) | ((uint32_t)lroundf(result[0]) << 16) | ((uint32_t)lroundf(result[1]) << 8) | (uint32_t)lroundf(result[2]);
            store_premultiplied(out + col * 4, mapped, FORMAT_ARGB_8888);
        }
    }
    CGImageRef image = CGBitmapContextCreateImage(copy->context);
    bitmap_free(copy);
    return image;
}

/// The alpha of `src`'s rect as a DeviceGray image, for CGContextClipToMask.
static CGImageRef alpha_mask_image(HaruBitmap *src, CGRect rect) {
    size_t width = (size_t)rect.size.width, height = (size_t)rect.size.height;
    uint8_t *gray = malloc(width * height);
    if (!gray) return NULL;
    for (size_t row = 0; row < height; row++) {
        const uint8_t *in = src->pixels + (((size_t)rect.origin.y + row) * (size_t)src->width + (size_t)rect.origin.x) * 4;
        for (size_t col = 0; col < width; col++) gray[row * width + col] = in[col * 4 + 3];
    }
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, gray, (CFIndex)(width * height), kCFAllocatorMalloc);
    CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceGray();
    CGImageRef image = CGImageCreate(width, height, 8, 8, width, space, kCGImageAlphaNone, provider, NULL, false, kCGRenderingIntentDefault);
    CGColorSpaceRelease(space);
    CGDataProviderRelease(provider);
    CFRelease(data);
    return image;
}

static void JNICALL ng_draw_bitmap(JNIEnv *env, jclass cls, jlong dst_handle, jlong src_handle, jintArray src_rect, jfloatArray dst_rect,
                                   jfloatArray matrix, jfloatArray clips, jint clip_count, jintArray paint_ints, jfloatArray paint_floats,
                                   jfloatArray color_matrix) {
    HaruBitmap *dst = handle_bitmap(dst_handle), *src = handle_bitmap(src_handle);
    if (!dst || !src) return;
    jint sr[4];
    jfloat dr[4], m[6], pf[2];
    jint pi[6];
    (*env)->GetIntArrayRegion(env, src_rect, 0, 4, sr);
    (*env)->GetFloatArrayRegion(env, dst_rect, 0, 4, dr);
    (*env)->GetFloatArrayRegion(env, matrix, 0, 6, m);
    (*env)->GetIntArrayRegion(env, paint_ints, 0, 6, pi);
    (*env)->GetFloatArrayRegion(env, paint_floats, 0, 2, pf);
    jsize clip_length = clips ? (*env)->GetArrayLength(env, clips) : 0;
    float *clip_values = clip_length > 0 ? malloc(sizeof(float) * (size_t)clip_length) : NULL;
    if (clip_values) (*env)->GetFloatArrayRegion(env, clips, 0, clip_length, clip_values);
    float cm[20];
    bool has_color_matrix = color_matrix && (*env)->GetArrayLength(env, color_matrix) >= 20;
    if (has_color_matrix) (*env)->GetFloatArrayRegion(env, color_matrix, 0, 20, cm);

    CGRect source_rect = CGRectMake(sr[0], sr[1], sr[2] - sr[0], sr[3] - sr[1]);
    if (source_rect.size.width <= 0 || source_rect.size.height <= 0) { free(clip_values); return; }
    CGImageRef image;
    bool mask = src->format == FORMAT_ALPHA_8;
    if (mask) {
        image = alpha_mask_image(src, source_rect);
    } else if (has_color_matrix) {
        image = filtered_image(src, source_rect, cm);
    } else {
        CGImageRef whole = CGBitmapContextCreateImage(src->context);
        image = whole ? CGImageCreateWithImageInRect(whole, source_rect) : NULL;
        if (whole) CGImageRelease(whole);
    }
    if (!image) { free(clip_values); return; }

    bool skip;
    CGBlendMode mode = blend_mode(pi[PAINT_BLEND], &skip);
    if (!skip) {
        begin_android_space(dst);
        apply_clips(dst, clip_values, clip_values ? clip_count : 0);
        CGContextConcatCTM(dst->context, affine(m));
        CGContextSetAlpha(dst->context, ((uint32_t)pi[PAINT_COLOR] >> 24) / 255.0);
        CGContextSetBlendMode(dst->context, mode);
        CGContextSetInterpolationQuality(dst->context, (pi[PAINT_FLAGS] & FLAG_FILTER_BITMAP) ? kCGInterpolationHigh : kCGInterpolationNone);
        CGContextSetShouldAntialias(dst->context, (pi[PAINT_FLAGS] & FLAG_ANTI_ALIAS) != 0);
        // Upright in the y-down space: draw from the rect's bottom edge, flipped back.
        CGContextTranslateCTM(dst->context, dr[0], dr[3]);
        CGContextScaleCTM(dst->context, 1, -1);
        CGRect target = CGRectMake(0, 0, dr[2] - dr[0], dr[3] - dr[1]);
        if (mask) {
            // Android draws ALPHA_8 bitmaps as coverage of the paint's color.
            CGContextSetAlpha(dst->context, 1);
            CGContextClipToMask(dst->context, target, image);
            set_color(dst->context, (uint32_t)pi[PAINT_COLOR], true);
            CGContextFillRect(dst->context, target);
        } else {
            CGContextDrawImage(dst->context, target, image);
        }
        CGContextRestoreGState(dst->context);
        conform_to_format(dst);
    }
    CGImageRelease(image);
    free(clip_values);
}

static float *copy_floats(JNIEnv *env, jfloatArray array, jsize *length) {
    *length = array ? (*env)->GetArrayLength(env, array) : 0;
    if (*length <= 0) return NULL;
    float *values = malloc(sizeof(float) * (size_t)*length);
    if (values) (*env)->GetFloatArrayRegion(env, array, 0, *length, values);
    return values;
}

static void JNICALL ng_draw_path(JNIEnv *env, jclass cls, jlong handle, jbyteArray verbs, jint verb_count, jfloatArray coords,
                                 jboolean even_odd, jfloatArray matrix, jfloatArray clips, jint clip_count, jintArray paint_ints,
                                 jfloatArray paint_floats) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap || verb_count <= 0) return;
    jbyte *v = malloc((size_t)verb_count);
    if (!v) return;
    (*env)->GetByteArrayRegion(env, verbs, 0, verb_count, v);
    jsize coord_count, clip_length;
    float *c = copy_floats(env, coords, &coord_count);
    float *clip_values = copy_floats(env, clips, &clip_length);
    jfloat m[6], pf[2];
    jint pi[6];
    (*env)->GetFloatArrayRegion(env, matrix, 0, 6, m);
    (*env)->GetIntArrayRegion(env, paint_ints, 0, 6, pi);
    (*env)->GetFloatArrayRegion(env, paint_floats, 0, 2, pf);

    CGMutablePathRef path = CGPathCreateMutable();
    jsize k = 0;
    for (jint i = 0; i < verb_count; i++) {
        switch (v[i]) {
        case 0: if (k + 2 <= coord_count) CGPathMoveToPoint(path, NULL, c[k], c[k + 1]); k += 2; break;
        case 1: if (k + 2 <= coord_count) CGPathAddLineToPoint(path, NULL, c[k], c[k + 1]); k += 2; break;
        case 2: if (k + 4 <= coord_count) CGPathAddQuadCurveToPoint(path, NULL, c[k], c[k + 1], c[k + 2], c[k + 3]); k += 4; break;
        case 3: if (k + 6 <= coord_count) CGPathAddCurveToPoint(path, NULL, c[k], c[k + 1], c[k + 2], c[k + 3], c[k + 4], c[k + 5]); k += 6; break;
        case 4: CGPathCloseSubpath(path); break;
        default: break;
        }
    }
    bool skip;
    CGBlendMode mode = blend_mode(pi[PAINT_BLEND], &skip);
    if (!skip && !CGPathIsEmpty(path)) {
        begin_android_space(bitmap);
        apply_clips(bitmap, clip_values, clip_values ? clip_count : 0);
        CGContextConcatCTM(bitmap->context, affine(m));
        CGContextSetBlendMode(bitmap->context, mode);
        apply_paint(bitmap->context, pi, pf);
        CGPathDrawingMode drawing;
        switch (pi[PAINT_STYLE]) {
        case STYLE_STROKE: drawing = kCGPathStroke; break;
        case STYLE_FILL_AND_STROKE: drawing = even_odd ? kCGPathEOFillStroke : kCGPathFillStroke; break;
        default: drawing = even_odd ? kCGPathEOFill : kCGPathFill;
        }
        CGContextAddPath(bitmap->context, path);
        CGContextDrawPath(bitmap->context, drawing);
        CGContextRestoreGState(bitmap->context);
        conform_to_format(bitmap);
    }
    CGPathRelease(path);
    free(v);
    free(c);
    free(clip_values);
}

static void JNICALL ng_draw_color(JNIEnv *env, jclass cls, jlong handle, jint color, jint blend, jfloatArray clips, jint clip_count) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap) return;
    jsize clip_length;
    float *clip_values = copy_floats(env, clips, &clip_length);
    bool skip;
    CGBlendMode mode = blend_mode(blend, &skip);
    if (!skip) {
        begin_android_space(bitmap);
        apply_clips(bitmap, clip_values, clip_values ? clip_count : 0);
        CGRect all = CGRectMake(0, 0, bitmap->width, bitmap->height);
        if (blend == 0) {
            CGContextClearRect(bitmap->context, all);
        } else {
            CGContextSetBlendMode(bitmap->context, mode);
            set_color(bitmap->context, (uint32_t)color, true);
            CGContextFillRect(bitmap->context, all);
        }
        CGContextRestoreGState(bitmap->context);
        conform_to_format(bitmap);
    }
    free(clip_values);
}

// MARK: Text

static CFStringRef java_string(JNIEnv *env, jstring text) {
    if (!text) return NULL;
    const jchar *chars = (*env)->GetStringChars(env, text, NULL);
    if (!chars) return NULL;
    CFStringRef string = CFStringCreateWithCharacters(NULL, (const UniChar *)chars, (*env)->GetStringLength(env, text));
    (*env)->ReleaseStringChars(env, text, chars);
    return string;
}

static CTFontRef make_font(JNIEnv *env, jstring family, jint weight, jboolean italic, jstring file, float size) {
    if (size <= 0) size = 12;
    CTFontRef font = NULL;
    CFStringRef path = java_string(env, file);
    if (path) {
        CFURLRef url = CFURLCreateWithFileSystemPath(NULL, path, kCFURLPOSIXPathStyle, false);
        CGDataProviderRef provider = url ? CGDataProviderCreateWithURL(url) : NULL;
        CGFontRef graphics_font = provider ? CGFontCreateWithDataProvider(provider) : NULL;
        if (graphics_font) font = CTFontCreateWithGraphicsFont(graphics_font, size, NULL, NULL);
        if (graphics_font) CGFontRelease(graphics_font);
        if (provider) CGDataProviderRelease(provider);
        if (url) CFRelease(url);
        CFRelease(path);
    }
    if (!font) {
        CFStringRef name = java_string(env, family);
        if (!name || CFStringCompare(name, CFSTR("sans-serif"), 0) == kCFCompareEqualTo || CFStringGetLength(name) == 0) {
            font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, NULL);
        } else if (CFStringCompare(name, CFSTR("serif"), 0) == kCFCompareEqualTo) {
            font = CTFontCreateWithName(CFSTR("TimesNewRomanPSMT"), size, NULL);
        } else if (CFStringCompare(name, CFSTR("monospace"), 0) == kCFCompareEqualTo) {
            font = CTFontCreateWithName(CFSTR("Menlo-Regular"), size, NULL);
        } else {
            font = CTFontCreateWithName(name, size, NULL);
        }
        if (name) CFRelease(name);
    }
    if (!font) return NULL;
    CTFontSymbolicTraits traits = 0;
    if (weight >= 600) traits |= kCTFontTraitBold;
    if (italic) traits |= kCTFontTraitItalic;
    if (traits) {
        CTFontRef styled = CTFontCreateCopyWithSymbolicTraits(font, size, NULL, traits, traits);
        if (styled) {
            CFRelease(font);
            font = styled;
        }
    }
    return font;
}

static CTLineRef make_line(CFStringRef text, CTFontRef font) {
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
    const void *values[] = {font, kCFBooleanTrue};
    CFDictionaryRef attributes = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef string = CFAttributedStringCreate(NULL, text, attributes);
    CTLineRef line = CTLineCreateWithAttributedString(string);
    CFRelease(string);
    CFRelease(attributes);
    return line;
}

static void read_font(JNIEnv *env, jfloatArray font, float out[3]) {
    out[0] = 12; out[1] = 1; out[2] = 0;
    if (font && (*env)->GetArrayLength(env, font) >= 3) (*env)->GetFloatArrayRegion(env, font, 0, 3, out);
    if (out[1] == 0) out[1] = 1;
}

static void JNICALL ng_draw_text(JNIEnv *env, jclass cls, jlong handle, jstring text, jfloat x, jfloat y, jstring family, jint weight,
                                 jboolean italic, jstring file, jfloatArray font_spec, jfloatArray matrix, jfloatArray clips, jint clip_count,
                                 jintArray paint_ints, jfloatArray paint_floats) {
    HaruBitmap *bitmap = handle_bitmap(handle);
    if (!bitmap) return;
    float spec[3];
    read_font(env, font_spec, spec);
    CFStringRef string = java_string(env, text);
    CTFontRef font = make_font(env, family, weight, italic, file, spec[0]);
    if (!string || !font) {
        if (string) CFRelease(string);
        if (font) CFRelease(font);
        return;
    }
    jfloat m[6], pf[2];
    jint pi[6];
    (*env)->GetFloatArrayRegion(env, matrix, 0, 6, m);
    (*env)->GetIntArrayRegion(env, paint_ints, 0, 6, pi);
    (*env)->GetFloatArrayRegion(env, paint_floats, 0, 2, pf);
    jsize clip_length;
    float *clip_values = copy_floats(env, clips, &clip_length);
    CTLineRef line = make_line(string, font);
    bool skip;
    CGBlendMode mode = blend_mode(pi[PAINT_BLEND], &skip);
    if (line && !skip) {
        begin_android_space(bitmap);
        apply_clips(bitmap, clip_values, clip_values ? clip_count : 0);
        CGContextConcatCTM(bitmap->context, affine(m));
        CGContextSetBlendMode(bitmap->context, mode);
        apply_paint(bitmap->context, pi, pf);
        CGContextSetTextDrawingMode(bitmap->context, pi[PAINT_STYLE] == STYLE_STROKE ? kCGTextStroke
                                    : pi[PAINT_STYLE] == STYLE_FILL_AND_STROKE ? kCGTextFillStroke : kCGTextFill);
        // Glyphs upright in the y-down space, with Paint's horizontal scale and skew.
        CGContextSetTextMatrix(bitmap->context, CGAffineTransformMake(spec[1], 0, -spec[2], -1, 0, 0));
        CGContextSetTextPosition(bitmap->context, x, y);
        CTLineDraw(line, bitmap->context);
        CGContextRestoreGState(bitmap->context);
        conform_to_format(bitmap);
    }
    if (line) CFRelease(line);
    CFRelease(font);
    CFRelease(string);
    free(clip_values);
}

static jfloat JNICALL ng_measure_text(JNIEnv *env, jclass cls, jstring text, jstring family, jint weight, jboolean italic, jstring file, jfloatArray font_spec) {
    float spec[3];
    read_font(env, font_spec, spec);
    CFStringRef string = java_string(env, text);
    CTFontRef font = make_font(env, family, weight, italic, file, spec[0]);
    double width = 0;
    if (string && font) {
        CTLineRef line = make_line(string, font);
        if (line) {
            width = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
            CFRelease(line);
        }
    }
    if (string) CFRelease(string);
    if (font) CFRelease(font);
    return (jfloat)(width * spec[1]);
}

static void JNICALL ng_font_metrics(JNIEnv *env, jclass cls, jstring family, jint weight, jboolean italic, jstring file, jfloatArray font_spec, jfloatArray out) {
    float spec[3];
    read_font(env, font_spec, spec);
    CTFontRef font = make_font(env, family, weight, italic, file, spec[0]);
    jfloat values[5] = {0, 0, 0, 0, 0};
    if (font) {
        CGRect box = CTFontGetBoundingBox(font);
        values[0] = (jfloat)-(box.origin.y + box.size.height); // top
        values[1] = (jfloat)-CTFontGetAscent(font);            // ascent
        values[2] = (jfloat)CTFontGetDescent(font);            // descent
        values[3] = (jfloat)-box.origin.y;                     // bottom
        values[4] = (jfloat)CTFontGetLeading(font);            // leading
        CFRelease(font);
    }
    (*env)->SetFloatArrayRegion(env, out, 0, 5, values);
}

static void JNICALL ng_text_bounds(JNIEnv *env, jclass cls, jstring text, jstring family, jint weight, jboolean italic, jstring file, jfloatArray font_spec, jfloatArray out) {
    float spec[3];
    read_font(env, font_spec, spec);
    CFStringRef string = java_string(env, text);
    CTFontRef font = make_font(env, family, weight, italic, file, spec[0]);
    jfloat values[4] = {0, 0, 0, 0};
    if (string && font) {
        CTLineRef line = make_line(string, font);
        if (line) {
            CGRect r = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
            if (!CGRectIsNull(r)) {
                values[0] = (jfloat)floor(r.origin.x * spec[1]);
                values[1] = (jfloat)floor(-(r.origin.y + r.size.height));
                values[2] = (jfloat)ceil((r.origin.x + r.size.width) * spec[1]);
                values[3] = (jfloat)ceil(-r.origin.y);
            }
            CFRelease(line);
        }
    }
    if (string) CFRelease(string);
    if (font) CFRelease(font);
    (*env)->SetFloatArrayRegion(env, out, 0, 4, values);
}

int haru_graphics_register(void *jni_env) {
    JNIEnv *env = (JNIEnv *)jni_env;
    jclass cls = (*env)->FindClass(env, "oneechan/host/platform/NativeGraphics");
    if (!cls) {
        (*env)->ExceptionClear(env);
        return -1;
    }
    JNINativeMethod methods[] = {
        {"version", "()I", (void *)ng_version},
        {"create", "(III)J", (void *)ng_create},
        {"free", "(J)V", (void *)ng_free},
        {"probe", "([BII[I)Ljava/lang/String;", (void *)ng_probe},
        {"decode", "([BIIIIIIZ)J", (void *)ng_decode},
        {"getPixels", "(J[IIIIIII)V", (void *)ng_get_pixels},
        {"setPixels", "(J[IIIIIII)V", (void *)ng_set_pixels},
        {"readRaw", "(J[BI)V", (void *)ng_read_raw},
        {"writeRaw", "(J[BI)V", (void *)ng_write_raw},
        {"encode", "(JII)[B", (void *)ng_encode},
        {"drawBitmap", "(JJ[I[F[F[FI[I[F[F)V", (void *)ng_draw_bitmap},
        {"drawPath", "(J[BI[FZ[F[FI[I[F)V", (void *)ng_draw_path},
        {"drawColor", "(JII[FI)V", (void *)ng_draw_color},
        {"drawText", "(JLjava/lang/String;FFLjava/lang/String;IZLjava/lang/String;[F[F[FI[I[F)V", (void *)ng_draw_text},
        {"measureText", "(Ljava/lang/String;Ljava/lang/String;IZLjava/lang/String;[F)F", (void *)ng_measure_text},
        {"fontMetrics", "(Ljava/lang/String;IZLjava/lang/String;[F[F)V", (void *)ng_font_metrics},
        {"textBounds", "(Ljava/lang/String;Ljava/lang/String;IZLjava/lang/String;[F[F)V", (void *)ng_text_bounds},
    };
    jint rc = (*env)->RegisterNatives(env, cls, methods, (jint)(sizeof methods / sizeof methods[0]));
    if (rc != 0) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, cls);
    return rc == 0 ? 0 : -2;
}

#else

int haru_graphics_register(void *jni_env) { return -1; }

#endif
