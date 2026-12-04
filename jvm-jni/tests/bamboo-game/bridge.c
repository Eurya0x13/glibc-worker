#define _GNU_SOURCE
#include "guest.h"
#include "jvm_adapter.h"

#include <android/log.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define LOG(...) \
  __android_log_print(ANDROID_LOG_INFO, "GWGameExperiment", __VA_ARGS__)

static const struct gw_jvm_profile_v2 profile = {
    .abi_version = GW_JVM_PROFILE_ABI_V2,
    .struct_size = sizeof profile,
    .family = GW_JVM_NATIVE_LIBRARIES_18,
    .name = "angelaura-17-arm64",
    .libjava_sha256 =
        "86a8c6cd4c5b8058a8495e394373565ea6c4eaf4d6a99446fa4aa9c753148f0c",
    .libjvm_sha256 =
        "8108f612d66066964ce3c8cd55c4a75df2f58e10a8dd4006ea7e80a48193a4a8",
};

static int start(JNIEnv *env, jclass bridge, const char *lib, const char *java,
                 const char *aliases, const char *temp) {
  const char *names[] = {"libtrial_loader.so", "libtrial_service.so",
                         "libtrial_snappy.so", "libtrial_ie.so",
                         "libtrial_recovery.so"};
  char paths[5][PATH_MAX];
  for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
    int len = snprintf(paths[i], sizeof paths[i], "%s/%s", lib, names[i]);
    if (len < 0 || len >= PATH_MAX) {
      return ENAMETOOLONG;
    }
  }

  if (setenv("GW_SNAPPY_TMPDIR", temp, 1)) {
    return errno;
  }
  struct gw_loader_error error = {0};
  int rc = gw_jvm_jni_set_profile(&profile, &error);
  if (rc == GW_OK) {
    rc = gw_jvm_adapter_install(env, java, NULL, &error);
  }
  LOG("adapter pid=%d tid=%d status=%d diagnostic=%s", getpid(), gettid(), rc,
      error.message);
  if (rc != GW_OK) {
    return EPROTO;
  }

  rc = guest_prepare(paths[0], aliases, paths[1], paths[2], paths[3], paths[4]);
  if (rc) {
    return rc;
  }
  jclass retained = (*env)->NewGlobalRef(env, bridge);
  if (!retained) {
    return ENOMEM;
  }
  return guest_watch_load(env, retained, "bundled");
}

JNIEXPORT jint JNICALL Java_dev_bamboo_game_GlibcWorker_initialize(
    JNIEnv *env, jclass bridge, jstring lib, jstring java, jstring aliases,
    jstring temp) {
  jstring args[] = {lib, java, aliases, temp};
  const char *paths[4] = {0};
  int rc = ENOMEM;
  for (size_t i = 0; i < sizeof args / sizeof args[0]; ++i) {
    paths[i] = (*env)->GetStringUTFChars(env, args[i], NULL);
    if (!paths[i]) {
      goto done;
    }
  }
  rc = start(env, bridge, paths[0], paths[1], paths[2], paths[3]);

done:
  for (size_t i = 0; i < sizeof args / sizeof args[0]; ++i) {
    if (paths[i]) {
      (*env)->ReleaseStringUTFChars(env, args[i], paths[i]);
    }
  }
  LOG("initialize pid=%d tid=%d status=%d", getpid(), gettid(), rc);
  return rc;
}

JNIEXPORT jstring JNICALL
Java_dev_bamboo_game_GlibcWorker_evidence(JNIEnv *env, jclass bridge) {
  (void)bridge;
  struct guest_evidence e;
  guest_evidence(&e);
  char out[512];
  snprintf(
      out, sizeof out,
      "pid=%d tid=%d load_entry=%d loads=%d tls_checks=%d address_decode=%d "
      "owner_calls=%d errors=%d",
      getpid(), gettid(), e.load_entry, e.loads, e.tls_checks,
      e.calls[SNAPPY_ADDRESS_DECODE], e.owner_calls, e.errors);
  LOG("%s", out);
  return (*env)->NewStringUTF(env, out);
}

JNIEXPORT jint JNICALL
Java_dev_bamboo_game_GlibcWorker_attachSignals(JNIEnv *env, jclass bridge) {
  (void)bridge;
  return guest_carrier_signals_attach(env);
}

JNIEXPORT jint JNICALL
Java_dev_bamboo_game_GlibcWorker_probeSignals(JNIEnv *env, jclass bridge) {
  (void)bridge;
  return guest_carrier_signals_probe(env);
}

JNIEXPORT jint JNICALL
Java_dev_bamboo_game_GlibcWorker_retireCarrier(JNIEnv *env, jclass bridge) {
  (void)bridge;
  return guest_finish_carrier(env);
}

JNIEXPORT jint JNICALL
Java_dev_bamboo_game_GlibcWorker_closeProbe(JNIEnv *env, jclass bridge) {
  (void)bridge;
  return guest_carrier_close_probe(env);
}

JNIEXPORT jint JNICALL
Java_dev_bamboo_game_GlibcWorker_closeState(JNIEnv *env, jclass bridge) {
  (void)env;
  (void)bridge;
  return guest_carrier_close_state();
}

JNIEXPORT jboolean JNICALL
Java_dev_bamboo_game_GlibcWorker_unloaded(JNIEnv *env, jclass bridge) {
  (void)env;
  (void)bridge;
  return guest_is_closed();
}
