#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <iconv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *open_image(const char *path) {
  void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    fprintf(stderr, "%s: %s\n", path, dlerror());
  }

  assert(handle);
  return handle;
}

static void check_provider(const char *name, const char *path) {
  void *loaded = dlopen(name, RTLD_NOLOAD | RTLD_LAZY);
  assert(loaded);
  assert(open_image(path) == loaded);
}

static void check_cxx(const char *path, const char *conflict) {
  assert(dlopen("libstdc++.so.6", RTLD_NOLOAD | RTLD_LAZY) == NULL);
  if (conflict) {
    assert(!dlopen("./module-cxx.so", RTLD_NOW | RTLD_LOCAL));
    const char *error = dlerror();
    assert(error && strstr(error, "Guest dependency conflict") &&
           strstr(error, conflict));
    return;
  }

  void *module = open_image("./module-cxx.so");
  int (*call)(void) = (int (*)(void))dlsym(module, "guest_cxx_probe");
  assert(call && call() == 42);
  check_provider("libstdc++.so.6", path);
}

static void check_conversion(const char *encoding, char *source,
                             const char *expected) {
  iconv_t codec = iconv_open(encoding, "UTF-8");
  assert(codec != (iconv_t)-1);

  char output[16];
  char *target = output;
  size_t source_size = strlen(source), target_size = sizeof output;
  assert(iconv(codec, &source, &source_size, &target, &target_size) == 0);
  assert(source_size == 0 && sizeof output - target_size == strlen(expected));
  assert(memcmp(output, expected, strlen(expected)) == 0);
  assert(iconv_close(codec) == 0);
}

int main(int argc, char **argv) {
  assert(argc >= 5 && argc <= 7);
  assert(dlopen("libdl.so.2", RTLD_NOLOAD | RTLD_LAZY) == NULL);
  assert(dlopen("libgcc_s.so.1", RTLD_NOLOAD | RTLD_LAZY) == NULL);

  /* Resolve both dependencies from a cold DT_NEEDED lookup. */
  void *module = open_image("./module-link.so");
  assert(open_image("./module.so") == module);
  void *dependency = dlopen("libdl.so.2", RTLD_NOLOAD | RTLD_LAZY);
  assert(dependency);

  void *packaged = open_image(argv[1]);
  assert(packaged == dependency);
  assert(open_image("libdl.so.2") == packaged);
  assert(open_image(argv[2]) == packaged);
  assert(open_image(argv[3]) == packaged);
  check_provider("libgcc_s.so.1", argv[4]);
  if (argc >= 6) {
    check_cxx(argv[5], argc == 7 ? argv[6] : NULL);
  }
  /* The shadow-loader control also conflicts with gconv's own DT_NEEDED. */
  if (argc != 7 && getenv("GCONV_PATH")) {
    char latin[] = "A", hiragana[] = "\xe3\x81\x82";
    check_conversion("IBM1047", latin, "\xc1");
    check_conversion("EUC-JP", hiragana, "\xa4\xa2");
  }

  assert(dlopen("libdl.so", RTLD_NOW) == NULL);
  assert(dlopen("./dangling.so", RTLD_NOW) == NULL);
  assert(dlopen("./cycle-a.so", RTLD_NOW) == NULL);
  return 0;
}
