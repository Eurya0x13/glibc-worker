#pragma once
#include <jni.h>

enum domain_vm_mode {
  VM_BENCHMARK,
  VM_CHECK_JNI,
  VM_CHECK_JNI_AND_TRACE_JIT,
  VM_CHECK_JNI_REDUCED_SIGNALS,
  VM_CHECK_JNI_EMBEDDED,
  VM_CHECK_JNI_INTERPRETED,
  VM_BENCHMARK_EMBEDDED
};

int domain_vm_start(JavaVM **, JNIEnv **, enum domain_vm_mode mode);

/* Optional per-VM library search and writable temporary directories. */
int domain_vm_start_with_paths(JavaVM **, JNIEnv **, enum domain_vm_mode mode,
                               const char *library_path, const char *tmpdir);
