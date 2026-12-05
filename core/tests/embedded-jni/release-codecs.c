#include "release-codecs.h"

enum { LZ4_INIT, LZ4_COMPRESS, LZ4_DECOMPRESS };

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

#define LZ4_JNI "Java_net_jpountz_lz4_LZ4JNI_"
#define LZ4_BUFFER_SIG "([BLjava/nio/ByteBuffer;II[BLjava/nio/ByteBuffer;II)I"

static const struct native_binding lz4[] = {
    [LZ4_INIT] = {LZ4_JNI "init", "()V", lz4_init},
    [LZ4_COMPRESS] = {LZ4_JNI "LZ4_1compress_1limitedOutput", LZ4_BUFFER_SIG,
                      lz4_compress},
    [LZ4_DECOMPRESS] = {LZ4_JNI "LZ4_1decompress_1safe", LZ4_BUFFER_SIG,
                        lz4_decompress},
};

const struct native_binding *lz4_bindings(size_t *count) {
  *count = sizeof lz4 / sizeof *lz4;
  return lz4;
}
