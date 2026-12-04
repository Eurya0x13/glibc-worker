#include "host-transfer.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct buffer_access {
  jlong capacity;
  void *address;
};

static void throw_class(JNIEnv *env, const char *name, const char *message) {
  if (!(*env)->ExceptionCheck(env)) {
    jclass cls = (*env)->FindClass(env, name);
    if (cls) {
      (*env)->ThrowNew(env, cls, message);
      (*env)->DeleteLocalRef(env, cls);
    }
  }
}

static void throw_snappy(JNIEnv *env, jobject codec, jint code) {
  jclass cls = (*env)->GetObjectClass(env, codec);
  if (!cls) {
    return;
  }
  jmethodID method = (*env)->GetMethodID(env, cls, "throw_error", "(I)V");
  if (method) {
    (*env)->CallVoidMethod(env, codec, method, code);
  }
  (*env)->DeleteLocalRef(env, cls);
}

static int byte_array(JNIEnv *env, jobject object,
                      struct buffer_access *access) {
  jclass cls = (*env)->FindClass(env, "[B");
  if (!cls) {
    return 0;
  }
  bool valid = (*env)->IsInstanceOf(env, object, cls);
  (*env)->DeleteLocalRef(env, cls);
  if (valid) {
    access->capacity = (*env)->GetArrayLength(env, object);
  }
  return valid;
}

static int writable(JNIEnv *env, jobject object) {
  jclass cls = (*env)->GetObjectClass(env, object);
  if (!cls) {
    return 0;
  }
  jmethodID read_only = (*env)->GetMethodID(env, cls, "isReadOnly", "()Z");
  (*env)->DeleteLocalRef(env, cls);
  if (!read_only) {
    return 0;
  }
  jboolean result = (*env)->CallBooleanMethod(env, object, read_only);
  if ((*env)->ExceptionCheck(env)) {
    return 0;
  }
  if (result) {
    throw_class(env, "java/lang/IllegalArgumentException",
                "Snappy destination is read-only");
  }
  return !result;
}

static int describe_buffers(JNIEnv *env, jobject codec, jobject source,
                            jobject destination, int array,
                            struct buffer_access *input,
                            struct buffer_access *output) {
  if (!source || !destination) {
    throw_class(env, "java/lang/NullPointerException", "Snappy buffer");
    return 0;
  }
  if (array) {
    if (byte_array(env, source, input) &&
        byte_array(env, destination, output)) {
      return 1;
    }
    throw_class(env, "java/lang/IllegalArgumentException",
                "Expected byte arrays");
    return 0;
  }

  input->capacity = (*env)->GetDirectBufferCapacity(env, source);
  output->capacity = (*env)->GetDirectBufferCapacity(env, destination);
  input->address = (*env)->GetDirectBufferAddress(env, source);
  output->address = (*env)->GetDirectBufferAddress(env, destination);
  if (!input->address || !output->address || input->capacity < 0 ||
      output->capacity < 0) {
    throw_snappy(env, codec, 3); /* NOT_A_DIRECT_BUFFER */
    return 0;
  }
  return writable(env, destination);
}

/* The raw decoder has no destination capacity argument. Its 32-bit Snappy
 * header sets an upper bound on bytes the pinned decoder may write. */
static bool decoded_bytes(const unsigned char *input, jint length,
                          size_t *size) {
  uint32_t result = 0;
  for (int i = 0; i < length && i < 5; ++i) {
    unsigned char byte = input[i];
    if (i == 4 && byte >= 16) {
      return false;
    }
    result |= (uint32_t)(byte & 127) << (i * 7);
    if (!(byte & 128)) {
      *size = result;
      return true;
    }
  }
  return false;
}

static void *allocate(JNIEnv *env, size_t size) {
  void *buffer = malloc(size ? size : 1);
  if (!buffer) {
    throw_class(env, "java/lang/OutOfMemoryError", "Snappy staging buffer");
  }
  return buffer;
}

jint host_transfer(JNIEnv *env, jobject codec, jobject source, jint offset,
                   jint length, jobject destination, jint position, int array,
                   int compress, void *entry,
                   int (*submit)(struct snappy_transfer *)) {
  struct buffer_access input = {0}, output = {0};
  if (!describe_buffers(env, codec, source, destination, array, &input,
                        &output)) {
    return 0;
  }
  if (offset < 0 || length < 0 || (jlong)offset + length > input.capacity ||
      position < 0 || position > output.capacity) {
    throw_class(env, "java/lang/IndexOutOfBoundsException",
                "Snappy buffer range");
    return 0;
  }
  jlong available = output.capacity - position;

  struct snappy_transfer job = {
      .entry = entry, .length = length, .array = array};
  job.input = allocate(env, length);
  if (!job.input) {
    return 0;
  }
  if (array) {
    (*env)->GetByteArrayRegion(env, source, offset, length, job.input);
  } else {
    memcpy(job.input, (char *)input.address + offset, length);
  }
  if ((*env)->ExceptionCheck(env)) {
    free(job.input);
    return 0;
  }

  size_t size = 32 + (size_t)length + (size_t)length / 6;
  if (!compress) {
    if (!decoded_bytes(job.input, length, &size)) {
      free(job.input);
      throw_snappy(env, codec, 5); /* FAILED_TO_UNCOMPRESS */
      return 0;
    }
    if (size > INT32_MAX || (jlong)size > available) {
      free(job.input);
      throw_class(env, "java/lang/IndexOutOfBoundsException",
                  "Snappy output buffer too small");
      return 0;
    }
  }

  job.output = allocate(env, size);
  if (!job.output) {
    free(job.input);
    return 0;
  }
  /* On a failed request the owner may still access the staged memory.
   * The submitter quarantines the entire fixture on transport failure. */
  if (!submit(&job)) {
    throw_class(env, "java/lang/IllegalStateException", "GNU transfer failed");
    return 0;
  }

  jint count = job.count;
  if (job.exception) {
    throw_snappy(env, codec, job.exception);
    count = 0;
  } else if (count < 0 || (size_t)count > size || count > available) {
    throw_class(env, "java/lang/IndexOutOfBoundsException",
                "Snappy output buffer too small");
    count = 0;
  } else if (array) {
    (*env)->SetByteArrayRegion(env, destination, position, count, job.output);
  } else {
    memcpy((char *)output.address + position, job.output, count);
  }
  free(job.output);
  free(job.input);
  return count;
}
