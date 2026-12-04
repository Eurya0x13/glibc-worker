#define _GNU_SOURCE
#include "dlopen_backend.h"
#include "loader_image.h"
#include "runtime.h"
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* The fixture admits exactly one double(double) binding and one open at a
 * time. Each libc executes on its own TLS and stack on the same kernel TID. */
static struct route_exchange x;
static uint64_t active;
static unsigned int resolutions, loads;

static void dispatch(enum route_op op) {
  x.op = op;
  domain_swap(&x.host, &x.guest);
}

static int resolve(void *context, const char *path, char image[GW_LOADER_PATH],
                   struct gw_loader_error *error, void *unused) {
  (void)context;
  (void)error;
  (void)unused;
  assert(strlen(path) < GW_LOADER_PATH);
  strcpy(image, path);
  resolutions++;
  return GW_OK;
}

static int load(void *context, uint64_t id, const char *image,
                int32_t *metadata, struct gw_loader_error *error) {
  (void)context;
  (void)error;
  assert(!active && !strcmp(image, x.image));
  x.request = image;
  dispatch(ROUTE_OPEN);
  x.request = NULL;
  active = id;
  loads++;
  *metadata = 0;
  return GW_OK;
}

static double call_guest(double value) {
  x.value = value;
  dispatch(ROUTE_CALL);
  return x.value;
}

static int find(void *context, uint64_t id, const char *name,
                const char *signature, void **result,
                struct gw_loader_error *error) {
  (void)context;
  (void)error;
  assert(active == id && signature && !strcmp(signature, "double(double)"));
  x.request = name;
  dispatch(ROUTE_FIND);
  x.request = NULL;
  *result = x.found ? (void *)call_guest : NULL;
  return x.found ? GW_OK : GW_NOT_FOUND;
}

static int close_module(void *context, uint64_t id,
                        struct gw_loader_error *error) {
  (void)context;
  (void)error;
  assert(active == id);
  dispatch(ROUTE_CLOSE);
  active = 0;
  return GW_OK;
}

static uint64_t current_module(void *context) {
  (void)context;
  return 0;
}

static void start_guest(char *loader, char *library_path, char *program) {
  char pointer[32];
  snprintf(pointer, sizeof pointer, "%lx", (unsigned long)(uintptr_t)&x);
  char *args[] = {loader, "--library-path", library_path, program, pointer};
  size_t bytes = 2 * 1024 * 1024;
  void *stack = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(stack != MAP_FAILED);

  Dl_info info;
  assert(dladdr(dlsym(RTLD_DEFAULT, "dlopen"), &info));
  x.host_libc = info.dli_fbase;
  x.tid = gettid();
  x.swap = domain_swap;
  struct gw_bootstrap_image image = gw_bootstrap_map(loader);
  x.guest.sp = (uintptr_t)gw_bootstrap_stack(image, stack, bytes, args, 5);
  x.guest.pc = (uintptr_t)image.entry;
#if defined(__x86_64__)
  __asm__ volatile("stmxcsr %0" : "=m"(x.guest.saved[6]));
  __asm__ volatile("fnstcw %0" : "=m"(x.guest.saved[7]));
#endif
  domain_swap(&x.host, &x.guest);
  assert(x.guest.tp && x.guest.tp != x.host.tp);
}

int main(int argc, char **argv) {
  assert(argc == 8);
#if defined(__x86_64__)
  unsigned long shadow_stack = 0;
  if (syscall(SYS_arch_prctl, 0x5005, &shadow_stack) == 0 && shadow_stack) {
    fputs("Core domain_swap requires CET shadow stacks disabled\n", stderr);
    return 77;
  }
#endif
  x.image = argv[4];
  x.helper_path = argv[5];
  x.math_path = argv[6];
  x.libc_path = argv[7];
  start_guest(argv[1], argv[2], argv[3]);

  const struct gw_dlopen_api_v1 *api =
      gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api);
  struct gw_loader_error error = {0};
  const struct gw_dlopen_config cfg = {
      .transport = {load, close_module, find, current_module},
      .resolve_image = resolve};
  assert(api && gw_dlopen_configure(&cfg, &error) == GW_OK);
  assert(gw_dlopen_activate(&error) == GW_OK);

  uint64_t previous = 0;
  void *platform = NULL;
  for (unsigned int i = 0; i < 4; i++) {
    struct gw_dlopen_library lib;
    assert(api->open(NULL, x.image, GW_OPEN_AUTO, &lib, &error) == GW_PASS);
    assert(!lib.handle && !error.code && resolutions == i && loads == i);
    if (!platform) {
      platform = dlopen(x.image, RTLD_NOW | RTLD_LOCAL);
      assert(platform);
      x.host_entry = dlsym(platform, "gw_route_entry");
      assert(x.host_entry);
    }
    assert(api->open(NULL, x.image, GW_OPEN_GUEST, &lib, &error) == GW_OK);
    assert(lib.handle != previous && api->owns_handle(lib.handle));

    void *function = NULL;
    const char *binding = "double(double)";
    assert(api->find(NULL, lib.handle, "absent", binding, &function, &error) ==
           GW_NOT_FOUND);
    assert(!function);
    assert(api->find(NULL, lib.handle, "gw_route_entry", binding, &function,
                     &error) == GW_OK);
    assert(function && gw_dlopen_scope_enter(lib.handle));
    double (*entry)(double) = function;
    assert(entry(0) == 1.0);
    double value = entry(1);
    assert(value > 0.540302305867 && value < 0.540302305869);
    assert(gw_dlopen_scope_leave(lib.handle));

    previous = lib.handle;
    assert(api->close(NULL, lib.handle, &error) == GW_OK && !active);
    double (*platform_entry)(double) = x.host_entry;
    assert(platform_entry(0) == 1.0);
    assert(api->find(NULL, previous, "gw_route_entry", binding, &function,
                     &error) == GW_ERROR);
    assert(!function && error.code == GW_E_HANDLE);
  }
  assert(!dlclose(platform));
  assert(resolutions == 4 && loads == 4 && gw_dlopen_stop(&error) == GW_OK);
  puts("Guest GNU route passed: four load/call/unload cycles");
  fflush(stdout);
  /* The disposable harness pins both libc images and their bootstrap stacks. */
  _exit(0);
}
