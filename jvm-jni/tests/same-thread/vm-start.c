#define _GNU_SOURCE
#include "vm-start.h"
#include <jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <fenv.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include "jre_layout_spike.h"
#include "jre-layout.h"
#endif

#if defined(__ANDROID__) && defined(JRE_PUBLIC_STARTUP)
#include <android/log.h>

static int vm_diagnostic(FILE *stream, const char *format, va_list args) {
  (void)stream;
  return __android_log_vprint(ANDROID_LOG_INFO, "GWHotSpot", format, args);
}
#endif

int domain_vm_start_with_paths(JavaVM **vm, JNIEnv **env,
                               enum domain_vm_mode mode,
                               const char *library_path, const char *tmpdir) {
  const char *home = getenv("GW_JAVA_HOME");
  const char *library = getenv("GW_JVM_LIB");
  const char *jar = getenv("GW_DOMAIN_JAR");
  const char *boot = getenv("GW_JAVA_BOOT_LIB");
  if (!home || !library || !jar || !boot) {
    fprintf(stderr,
            "HotSpot fixture requires explicit home, library, jar and boot "
            "paths\n");
    return 1;
  }
  void *handle = dlopen(library, RTLD_NOW | RTLD_GLOBAL);
  if (!handle) {
    fprintf(stderr, "HotSpot dlopen: %s\n", dlerror());
    return 1;
  }
  jint (*create)(JavaVM **, void **, void *) =
      dlsym(handle, "JNI_CreateJavaVM");
  if (!create) {
    return 1;
  }
#if defined(__ANDROID__) && \
    (JRE_EXPECTED_MAJOR == 21 || defined(JRE_PUBLIC_STARTUP))
  /* These artifacts use the regular layout and public invocation API. */
  const char *libraries[] = {"libverify.so", "libjava.so", "libnet.so",
                             "libnio.so"};
  for (size_t i = 0; i < sizeof libraries / sizeof libraries[0]; ++i) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", boot, libraries[i]) >=
        (int)sizeof path) {
      return 1;
    }
    if (!dlopen(path, RTLD_NOW | RTLD_GLOBAL)) {
      fprintf(stderr, "HotSpot dependency %s: %s\n", path, dlerror());
      return 1;
    }
  }
#elif defined(__ANDROID__)
  /* The runner verifies this exact libjvm profile before deploying it. */
  Dl_info info = {0};
  char cached_path[PATH_MAX];
  if (!dladdr((void *)create, &info) ||
      snprintf(cached_path, sizeof cached_path, "%s/%s", home,
               JRE_LIBJVM_PATH) >= (int)sizeof cached_path ||
      gw_spike_set_jre_layout(&info, cached_path)) {
    return 1;
  }
#endif
  char home_arg[PATH_MAX], cp_arg[PATH_MAX], boot_arg[PATH_MAX];
  if (snprintf(home_arg, sizeof home_arg, "-Djava.home=%s", home) >=
          (int)sizeof home_arg ||
      snprintf(cp_arg, sizeof cp_arg, "-Djava.class.path=%s", jar) >=
          (int)sizeof cp_arg ||
      snprintf(boot_arg, sizeof boot_arg, "-Dsun.boot.library.path=%s", boot) >=
          (int)sizeof boot_arg) {
    return 1;
  }

  /* PrintCompilation writes partial lines to stdout. Only the HotSpot JIT
     fixture needs that trace; conformance records must have their own lines. */
  char *jit_trace = mode == VM_CHECK_JNI_AND_TRACE_JIT
                        ? "-XX:+PrintCompilation"
                        : "-XX:-PrintCompilation";
  char library_arg[PATH_MAX];
  if (library_path &&
      snprintf(library_arg, sizeof library_arg, "-Djava.library.path=%s",
               library_path) >= (int)sizeof library_arg) {
    return 1;
  }
  char tmp_arg[PATH_MAX];
  if (snprintf(tmp_arg, sizeof tmp_arg, "-Djava.io.tmpdir=%s",
               tmpdir ? tmpdir : ".") >= (int)sizeof tmp_arg) {
    return 1;
  }

  JavaVMOption options[] = {{.optionString = home_arg},
                            {.optionString = cp_arg},
                            {.optionString = boot_arg},
                            {.optionString = tmp_arg},
                            {.optionString = "-Xms16m"},
                            {.optionString = "-Xmx128m"},
                            {.optionString = "-XX:+UseSerialGC"},
                            {.optionString = "-XX:-UsePerfData"},
                            {.optionString = "-XX:ActiveProcessorCount=2"},
                            {.optionString = jit_trace},
#if JRE_EXPECTED_MAJOR >= 25
                            {.optionString = "--enable-native-access=ALL-UNNAMED"},
#endif
                            {0},
                            {0},
                            {0},
                            {0},
                            {0},
                            {0},
                            {0}};
  JavaVMInitArgs init = {.version = JNI_VERSION_1_6,
                         .nOptions = sizeof options / sizeof options[0] - 7,
                         .options = options,
                         .ignoreUnrecognized = JNI_FALSE};
  if (library_path) {
    options[init.nOptions++].optionString = library_arg;
  }
  int embedded = mode == VM_CHECK_JNI_EMBEDDED || mode == VM_BENCHMARK_EMBEDDED;
  int check_jni = mode != VM_BENCHMARK && mode != VM_BENCHMARK_EMBEDDED;
  if (check_jni) {
    options[init.nOptions++].optionString = "-Xcheck:jni";
  }
  if (mode == VM_CHECK_JNI_REDUCED_SIGNALS || embedded ||
      mode == VM_CHECK_JNI_INTERPRETED) {
    options[init.nOptions++].optionString = "-Xrs";
  }
  if (mode == VM_CHECK_JNI_INTERPRETED) {
    options[init.nOptions++].optionString = "-Xint";
  } else if (!embedded) {
    options[init.nOptions++].optionString = "-Xbatch";
    options[init.nOptions++].optionString = "-XX:-TieredCompilation";
    options[init.nOptions++].optionString = "-XX:CompileThreshold=100";
  }
#if defined(__ANDROID__) && defined(JRE_PUBLIC_STARTUP)
  options[init.nOptions++] = (JavaVMOption){"vfprintf", (void *)vm_diagnostic};
#endif

  if (embedded) {
    printf("HOTSPOT_EMBEDDED check_jni=%d\n", check_jni);
  }
  jint status = create(vm, (void **)env, &init);
  printf("HOTSPOT_CREATE status=%d\n", status);
  fflush(stdout);
  if (status != JNI_OK) {
    return 1;
  }
  return 0;
}

int domain_vm_start(JavaVM **vm, JNIEnv **env, enum domain_vm_mode mode) {
  return domain_vm_start_with_paths(vm, env, mode, NULL, NULL);
}
