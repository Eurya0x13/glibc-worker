#ifndef JNI_SIGNATURE_H
#define JNI_SIGNATURE_H
#include <ffi.h>
#include "full_protocol.h"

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
