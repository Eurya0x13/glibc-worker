/* Exercise the GNU loader's actual dependency and mapping generations. */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>

typedef int (*resolve_code)(void *, const void *, struct link_map **,
                            uint64_t *);

static uint64_t expect_origin(resolve_code resolve, void *owner, void *library,
                              const char *symbol, int retention) {
  struct link_map *expected = NULL, *actual = NULL;
  uint64_t serial = 0;
  void *address = dlsym(library, symbol);
  assert(address && !dlinfo(library, RTLD_DI_LINKMAP, &expected));
  assert(resolve(owner, address, &actual, &serial) == retention);
  assert(expected && actual == expected);
  return serial;
}

int main(void) {
  resolve_code resolve = (resolve_code)dlvsym(
      RTLD_DEFAULT, "__gw_domain_code_origin", "GLIBC_PRIVATE");
  assert(resolve);

  void *owner = dlopen("libm.so.6", RTLD_NOW | RTLD_LOCAL);
  void *dependency = dlopen("libc.so.6", RTLD_NOW | RTLD_LOCAL);
  void *outside = dlopen("libBrokenLocale.so.1", RTLD_NOW | RTLD_LOCAL);
  assert(owner && dependency && outside);
  uint64_t own = expect_origin(resolve, owner, owner, "ceil", 1);
  uint64_t needed = expect_origin(resolve, owner, dependency, "malloc", 1);
  uint64_t independent =
      expect_origin(resolve, owner, outside, "__ctype_get_mb_cur_max", 2);
  assert(own != needed && needed != independent && own != independent);

  struct link_map *map = NULL;
  uint64_t serial = 0;
  assert(!resolve(owner, &serial, &map, &serial) && !map);
  assert(!dlclose(outside));
  outside = dlopen("libBrokenLocale.so.1", RTLD_NOW | RTLD_LOCAL);
  assert(outside);
  assert(expect_origin(resolve, owner, outside, "__ctype_get_mb_cur_max", 2) !=
         independent);

  assert(!dlclose(outside) && !dlclose(dependency) && !dlclose(owner));
  puts("GNU code provenance PASS");
}
