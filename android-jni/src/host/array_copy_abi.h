#ifndef GW_ARRAY_COPY_ABI_H
#define GW_ARRAY_COPY_ABI_H

#include <jni.h>
#include <stddef.h>

/* The Zig JNI adapters build without either VM's header on their include path.
 * Keep the table indices and scalars checked against the actual Host header. */
#define JNI_SLOT(name, index)                                                \
  _Static_assert(                                                            \
      offsetof(struct JNINativeInterface, name) == (index) * sizeof(void *), \
      "Zig array JNI slot: " #name)
#define JNI_PRIMITIVE_SLOTS(Type, i)                 \
  JNI_SLOT(Get##Type##ArrayElements, 183 + (i));     \
  JNI_SLOT(Release##Type##ArrayElements, 191 + (i)); \
  JNI_SLOT(Get##Type##ArrayRegion, 199 + (i));       \
  JNI_SLOT(Set##Type##ArrayRegion, 207 + (i))

JNI_SLOT(Throw, 13);
JNI_SLOT(ExceptionOccurred, 15);
JNI_SLOT(ExceptionClear, 17);
JNI_SLOT(DeleteLocalRef, 23);
JNI_SLOT(GetArrayLength, 171);
JNI_SLOT(ExceptionCheck, 228);
JNI_PRIMITIVE_SLOTS(Boolean, 0);
JNI_PRIMITIVE_SLOTS(Byte, 1);
JNI_PRIMITIVE_SLOTS(Char, 2);
JNI_PRIMITIVE_SLOTS(Short, 3);
JNI_PRIMITIVE_SLOTS(Int, 4);
JNI_PRIMITIVE_SLOTS(Long, 5);
JNI_PRIMITIVE_SLOTS(Float, 6);
JNI_PRIMITIVE_SLOTS(Double, 7);
_Static_assert(JNI_TRUE == 1 && JNI_COMMIT == 1 && JNI_ABORT == 2,
               "Zig array JNI constants");
_Static_assert(sizeof(jboolean) == 1 && sizeof(jbyte) == 1 &&
                   sizeof(jchar) == 2 && sizeof(jshort) == 2 &&
                   sizeof(jint) == 4 && sizeof(jsize) == 4 &&
                   sizeof(jlong) == 8 && sizeof(jfloat) == 4 &&
                   sizeof(jdouble) == 8,
               "Zig array JNI scalar widths");

#undef JNI_PRIMITIVE_SLOTS
#undef JNI_SLOT

struct gw_array_copy_stats {
  unsigned long hits, misses, fallback;
  size_t retained_bytes;
  unsigned active;
};

__attribute__((visibility("hidden"))) void fh_array_copy_snapshot(
    struct gw_array_copy_stats *);

#endif
