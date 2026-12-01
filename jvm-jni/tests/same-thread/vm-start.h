#pragma once
#include <jni.h>

enum domain_vm_mode { VM_BENCHMARK, VM_CHECK_JNI, VM_CHECK_JNI_AND_TRACE_JIT };

int domain_vm_start(JavaVM **, JNIEnv **, enum domain_vm_mode mode);
