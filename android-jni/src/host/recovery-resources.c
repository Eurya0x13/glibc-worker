#include "recovery-resources.h"
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum resource_kind { FRAME, MONITOR, ARRAY };

struct gw_jni_recovery_resource {
  enum resource_kind kind;
  jobject object;
  jbyte *view;
};

static int reserve(struct gw_jni_recovery_resources *entry) {
  if (entry->count != entry->capacity) {
    return 1;
  }
  if (entry->capacity >
      SIZE_MAX / sizeof(struct gw_jni_recovery_resource) / 2) {
    return 0;
  }

  size_t capacity = entry->capacity ? entry->capacity * 2 : 4;
  struct gw_jni_recovery_resource *resources =
      realloc(entry->entries, capacity * sizeof *resources);
  if (!resources) {
    return 0;
  }

  entry->entries = resources;
  entry->capacity = capacity;
  return 1;
}

static void forget(struct gw_jni_recovery_resources *entry,
                   enum resource_kind kind, jobject object, jbyte *view) {
  for (size_t i = entry->count; i; --i) {
    struct gw_jni_recovery_resource *item = &entry->entries[i - 1];
    if (item->kind == kind && item->object == object && item->view == view) {
      memmove(item, item + 1, (entry->count - i) * sizeof *item);
      --entry->count;
      return;
    }
  }
}

jint gw_jni_recovery_push_frame(struct gw_jni_recovery_resources *entry,
                                jint count) {
  JNIEnv *env = entry->env;
  if (!reserve(entry)) {
    return JNI_ERR;
  }

  jint result = (*env)->PushLocalFrame(env, count);
  if (result == JNI_OK) {
    entry->entries[entry->count++] =
        (struct gw_jni_recovery_resource){.kind = FRAME};
  }
  return result;
}

jobject gw_jni_recovery_pop_frame(struct gw_jni_recovery_resources *entry,
                                  jobject reference) {
  JNIEnv *env = entry->env;
  if (!entry->count || entry->entries[entry->count - 1].kind != FRAME) {
    return NULL;
  }

  --entry->count;
  return (*env)->PopLocalFrame(env, reference);
}

jint gw_jni_recovery_enter_monitor(struct gw_jni_recovery_resources *entry,
                                   jobject object) {
  JNIEnv *env = entry->env;
  if (!reserve(entry)) {
    return JNI_ERR;
  }

  jint result = (*env)->MonitorEnter(env, object);
  if (result == JNI_OK) {
    entry->entries[entry->count++] =
        (struct gw_jni_recovery_resource){MONITOR, object, NULL};
  }
  return result;
}

jint gw_jni_recovery_exit_monitor(struct gw_jni_recovery_resources *entry,
                                  jobject object) {
  JNIEnv *env = entry->env;
  jint result = (*env)->MonitorExit(env, object);
  if (result == JNI_OK) {
    forget(entry, MONITOR, object, NULL);
  }
  return result;
}

jbyte *gw_jni_recovery_get_bytes(struct gw_jni_recovery_resources *entry,
                                 jbyteArray array, jboolean *copied) {
  JNIEnv *env = entry->env;
  if (!reserve(entry)) {
    return NULL;
  }

  jbyte *view = (*env)->GetByteArrayElements(env, array, copied);
  if (view) {
    entry->entries[entry->count++] =
        (struct gw_jni_recovery_resource){ARRAY, array, view};
  }
  return view;
}

void gw_jni_recovery_release_bytes(struct gw_jni_recovery_resources *entry,
                                   jbyteArray array, jbyte *view, jint mode) {
  JNIEnv *env = entry->env;
  (*env)->ReleaseByteArrayElements(env, array, view, mode);
  if (mode != JNI_COMMIT) {
    forget(entry, ARRAY, array, view);
  }
}

int gw_jni_recovery_release_all(struct gw_jni_recovery_resources *entry) {
  JNIEnv *env = entry->env;
  int error = 0;
  while (entry->count) {
    struct gw_jni_recovery_resource resource = entry->entries[--entry->count];
    switch (resource.kind) {
      case ARRAY:
        (*env)->ReleaseByteArrayElements(env, resource.object, resource.view,
                                         JNI_ABORT);
        break;
      case MONITOR:
        if ((*env)->MonitorExit(env, resource.object) != JNI_OK) {
          error = EPROTO;
        }
        break;
      case FRAME:
        (*env)->PopLocalFrame(env, NULL);
        break;
    }
  }
  free(entry->entries);
  entry->entries = NULL;
  entry->capacity = 0;
  return error;
}
