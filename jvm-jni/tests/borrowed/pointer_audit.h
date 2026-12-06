#ifndef GW_TEST_POINTER_AUDIT_H
#define GW_TEST_POINTER_AUDIT_H

#ifndef DEBUG
#error "pointer_audit is for DEBUG test builds only"
#endif

#include <jni.h>

jlong gw_audit_alloc(JNIEnv *, jclass, jint);
jobject gw_audit_buffer(JNIEnv *, jclass, jlong);
void gw_audit_check(JNIEnv *, jclass, jlong, jobject, jint, jint, jboolean);
void gw_audit_free(JNIEnv *, jclass, jlong, jobject);

#endif
