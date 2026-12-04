/* GNU user-mode control for the unmodified ARM64 JNI artifact's public C ABI.
 */
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct rocksdb_t db;
typedef struct rocksdb_options_t options;
typedef struct rocksdb_readoptions_t read_options;
typedef struct rocksdb_writeoptions_t write_options;

static struct {
  options *(*options_create)(void);
  void (*options_destroy)(options *);
  void (*options_set_create_if_missing)(options *, unsigned char);
  write_options *(*writeoptions_create)(void);
  void (*writeoptions_destroy)(write_options *);
  read_options *(*readoptions_create)(void);
  void (*readoptions_destroy)(read_options *);
  db *(*open)(const options *, const char *, char **);
  void (*close)(db *);
  void (*put)(db *, const write_options *, const char *, size_t, const char *,
              size_t, char **);
  char *(*get)(db *, const read_options *, const char *, size_t, size_t *,
               char **);
  void (*free)(void *);
} api;

static void *lookup(void *image, const char *symbol) {
  void *entry = dlsym(image, symbol);

  if (!entry) {
    fprintf(stderr, "%s: %s\n", symbol, dlerror());
    exit(1);
  }
  return entry;
}

static int exercise(const char *directory) {
  options *opt = api.options_create();
  write_options *writer = api.writeoptions_create();
  read_options *reader = api.readoptions_create();
  api.options_set_create_if_missing(opt, 1);

  char *error = NULL, *value = NULL;
  db *handle = api.open(opt, directory, &error);
  size_t bytes = 0;
  if (handle && !error) {
    api.put(handle, writer, "k", 1, "ok", 2, &error);
    if (!error) {
      value = api.get(handle, reader, "k", 1, &bytes, &error);
    }
  }
  int verified = !error && value && bytes == 2 && memcmp(value, "ok", 2) == 0;

  if (error) {
    fprintf(stderr, "DB: %s\n", error);
  }
  api.free(error);
  api.free(value);
  if (handle) {
    api.close(handle);
  }
  api.readoptions_destroy(reader);
  api.writeoptions_destroy(writer);
  api.options_destroy(opt);
  return verified;
}

int gw_rocks_walk(const char *library, const char *directory) {
  setvbuf(stdout, NULL, _IONBF, 0);
  puts("GW_BEGIN_LOAD");
  void *image = dlopen(library, RTLD_NOW | RTLD_LOCAL);
  if (!image) {
    fprintf(stderr, "DSO: %s\n", dlerror());
    return 2;
  }

#define LOOKUP(fn) api.fn = lookup(image, "rocksdb_" #fn)
  LOOKUP(options_create);
  LOOKUP(options_destroy);
  LOOKUP(options_set_create_if_missing);
  LOOKUP(writeoptions_create);
  LOOKUP(writeoptions_destroy);
  LOOKUP(readoptions_create);
  LOOKUP(readoptions_destroy);
  LOOKUP(open);
  LOOKUP(put);
  LOOKUP(get);
  LOOKUP(close);
  LOOKUP(free);

  puts("GW_BEGIN_DB");
  if (!exercise(directory)) {
    return 1;
  }
  puts("GW_BEGIN_CLOSE");
  if (dlclose(image)) {
    return 1;
  }

  return 0;
}

#ifndef GW_ROCKS_LIBRARY
int main(int argc, char **argv) {
  if (argc != 3) {
    return 2;
  }
  int status = gw_rocks_walk(argv[1], argv[2]);
  if (status) {
    return status;
  }

  /* Positive control: an observed action change on a disposable process. */
  puts("GW_BEGIN_CONTROL");
  if (signal(SIGUSR1, SIG_IGN) == SIG_ERR) {
    return 1;
  }
  puts("GW_VERIFIED");
  return 0;
}
#endif
