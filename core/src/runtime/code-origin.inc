/* Inspect a function's mapping under the GNU dynamic loader lock.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

int __gw_domain_code_origin(void *, const void *, struct link_map **,
                            uint64_t *);

int __gw_domain_code_origin(void *owner_handle, const void *address,
                            struct link_map **provider, uint64_t *serial) {
  const ElfW(Addr) addr = DL_LOOKUP_ADDRESS(address);
  struct link_map *owner = owner_handle;
  int result = 0;

  __rtld_lock_lock_recursive(GL(dl_load_lock));
  struct link_map *map = _dl_find_dso_for_object(addr);
  if (map) {
    for (unsigned i = 0; i < map->l_phnum; i++) {
      const ElfW(Phdr) *ph = &map->l_phdr[i];
      if (ph->p_type == PT_LOAD && (ph->p_flags & PF_X) &&
          addr - (map->l_addr + ph->p_vaddr) < ph->p_memsz) {
        *provider = map;
        *serial = map->l_serial;
        result = 2;
        break;
      }
    }
  }

  if (result && owner) {
    if (owner == map) {
      result = 1;
    } else if (owner->l_initfini) {
      /* dl-close.c uses this list to keep normal dependencies mapped. */
      for (struct link_map **p = owner->l_initfini; *p; p++) {
        if (*p == map) {
          result = 1;
          break;
        }
      }
    }
  }
  __rtld_lock_unlock_recursive(GL(dl_load_lock));
  return result;
}
