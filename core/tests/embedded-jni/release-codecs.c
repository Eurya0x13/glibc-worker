#include "release-codecs.h"

enum { ZSTD_BOUND, ZSTD_COMPRESS, ZSTD_DECOMPRESS, ZSTD_ERROR };

enum { LZ4_INIT, LZ4_COMPRESS, LZ4_DECOMPRESS };

static jlong JNICALL zstd_bound(JNIEnv *env, jclass type, jlong size) {
  jlong(JNICALL * fn)(JNIEnv *, jclass, jlong) =
      guest_native_enter(env, ZSTD_BOUND);
  if (!fn) {
    return -1;
  }

  jlong result = fn(env, type, size);
  guest_native_leave(env);
  return result;
}

static jlong JNICALL zstd_compress(JNIEnv *env, jclass type, jlong dst,
                                   jlong dst_size, jlong src, jlong src_size,
                                   jint level, jboolean checksum) {
  (void)type;
  void *entry = guest_native_enter(env, ZSTD_COMPRESS);
  if (!entry) {
    return -1;
  }

  struct zstd_call call = {entry, dst, dst_size, src,      src_size,
                           0,     1,   level,    checksum, 0};
  jlong result = guest_zstd_call(env, &call);
  guest_native_leave(env);
  return result;
}

static jlong JNICALL zstd_decompress(JNIEnv *env, jclass type, jlong dst,
                                     jlong dst_size, jlong src,
                                     jlong src_size) {
  (void)type;
  void *entry = guest_native_enter(env, ZSTD_DECOMPRESS);
  if (!entry) {
    return -1;
  }

  struct zstd_call call = {.entry = entry,
                           .dst = dst,
                           .dst_size = dst_size,
                           .src = src,
                           .src_size = src_size};
  jlong result = guest_zstd_call(env, &call);
  guest_native_leave(env);
  return result;
}

static jstring JNICALL zstd_error(JNIEnv *env, jclass type, jlong error) {
  jstring(JNICALL * fn)(JNIEnv *, jclass, jlong) =
      guest_native_enter(env, ZSTD_ERROR);
  if (!fn) {
    return NULL;
  }

  jstring result = fn(env, type, error);
  guest_native_leave(env);
  return result;
}

static void JNICALL lz4_init(JNIEnv *env, jclass type) {
  void(JNICALL * fn)(JNIEnv *, jclass) = guest_native_enter(env, LZ4_INIT);
  if (fn) {
    fn(env, type);
    guest_native_leave(env);
  }
}

static jint lz4_transfer(JNIEnv *env, unsigned slot, jclass type,
                         jbyteArray src_array, jobject src, jint src_offset,
                         jint bytes, jbyteArray dst_array, jobject dst,
                         jint dst_offset, jint capacity) {
  if (src_array || dst_array || !src || !dst) {
    return -1;
  }

  jint(JNICALL * fn)(JNIEnv *, jclass, jbyteArray, jobject, jint, jint,
                     jbyteArray, jobject, jint, jint) =
      guest_native_enter(env, slot);
  if (!fn) {
    return -1;
  }

  jint result = fn(env, type, NULL, src, src_offset, bytes, NULL, dst,
                   dst_offset, capacity);
  guest_native_leave(env);
  return result;
}

static jint JNICALL lz4_compress(JNIEnv *env, jclass type, jbyteArray src_array,
                                 jobject src, jint src_offset, jint bytes,
                                 jbyteArray dst_array, jobject dst,
                                 jint dst_offset, jint capacity) {
  return lz4_transfer(env, LZ4_COMPRESS, type, src_array, src, src_offset,
                      bytes, dst_array, dst, dst_offset, capacity);
}

static jint JNICALL lz4_decompress(JNIEnv *env, jclass type,
                                   jbyteArray src_array, jobject src,
                                   jint src_offset, jint bytes,
                                   jbyteArray dst_array, jobject dst,
                                   jint dst_offset, jint capacity) {
  return lz4_transfer(env, LZ4_DECOMPRESS, type, src_array, src, src_offset,
                      bytes, dst_array, dst, dst_offset, capacity);
}

#define ZSTD_JNI "Java_com_github_luben_zstd_Zstd_"
#define LZ4_JNI "Java_net_jpountz_lz4_LZ4JNI_"
#define LZ4_BUFFER_SIG "([BLjava/nio/ByteBuffer;II[BLjava/nio/ByteBuffer;II)I"

static const struct native_binding zstd[] = {
    [ZSTD_BOUND] = {ZSTD_JNI "compressBound", "(J)J", zstd_bound},
    [ZSTD_COMPRESS] = {ZSTD_JNI "compressUnsafe", "(JJJJIZ)J", zstd_compress},
    [ZSTD_DECOMPRESS] = {ZSTD_JNI "decompressUnsafe", "(JJJJ)J",
                         zstd_decompress},
    [ZSTD_ERROR] = {ZSTD_JNI "getErrorName", "(J)Ljava/lang/String;",
                    zstd_error},
};

static const struct native_binding lz4[] = {
    [LZ4_INIT] = {LZ4_JNI "init", "()V", lz4_init},
    [LZ4_COMPRESS] = {LZ4_JNI "LZ4_1compress_1limitedOutput", LZ4_BUFFER_SIG,
                      lz4_compress},
    [LZ4_DECOMPRESS] = {LZ4_JNI "LZ4_1decompress_1safe", LZ4_BUFFER_SIG,
                        lz4_decompress},
};

const struct native_binding *codec_bindings(enum release_codec codec,
                                            size_t *count) {
  if (codec == CODEC_ZSTD) {
    *count = sizeof zstd / sizeof *zstd;
    return zstd;
  }
  *count = sizeof lz4 / sizeof *lz4;
  return lz4;
}
