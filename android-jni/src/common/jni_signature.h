#ifndef JNI_SIGNATURE_H
#define JNI_SIGNATURE_H
#include <ffi.h>
#include <string.h>
#include "full_protocol.h"

/* Read one complete field type (JVMS 4.3.2). All arrays and objects are
   pointers for libffi, but their descriptors still need a valid element
   type or a nonempty internal class name. */
static inline const char *sig_field(const char *s, char *type) {
  const char *start = s;
  while (*s == '[') {
    s++;
  }

  if (*s == 'L') {
    const char *component = ++s;
    for (; *s && *s != ';'; s++) {
      if (*s == '.' || *s == '[') {
        return NULL;
      }
      if (*s == '/') {
        if (s == component) {
          return NULL;
        }
        component = s + 1;
      }
    }
    if (*s != ';' || s == component) {
      return NULL;
    }
    *type = 'L';
  } else {
    if (!*s || !strchr("ZBCSIJFD", *s)) {
      return NULL;
    }
    *type = s == start ? *s : 'L';
  }
  return s + 1;
}

/* Consume the entire method descriptor before publishing the argument count
   and return type. Void is valid only as the complete return descriptor. */
static inline int sig_types(const char *s, char *types, int *count, char *ret) {
  if (!s || *s++ != '(') {
    return 0;
  }

  int n = 0;
  while (*s != ')') {
    if (n == FB_ARGS) {
      return 0;
    }
    s = sig_field(s, &types[n++]);
    if (!s) {
      return 0;
    }
  }
  s++;

  char result = 'V';
  if (*s == 'V') {
    s++;
  } else {
    s = sig_field(s, &result);
  }
  if (!s || *s) {
    return 0;
  }

  *count = n;
  *ret = result;
  return 1;
}

/* Descriptor char -> libffi type. Every reference form (objects and arrays)
   marshals as the platform pointer. */
static inline ffi_type *jni_ffi_type(char t) {
  switch (t) {
    case 'V':
      return &ffi_type_void;
    case 'Z':
      return &ffi_type_uint8;
    case 'B':
      return &ffi_type_sint8;
    case 'C':
      return &ffi_type_uint16;
    case 'S':
      return &ffi_type_sint16;
    case 'I':
      return &ffi_type_sint32;
    case 'J':
      return &ffi_type_sint64;
    case 'F':
      return &ffi_type_float;
    case 'D':
      return &ffi_type_double;
    default:
      return &ffi_type_pointer;
  }
}
#endif
