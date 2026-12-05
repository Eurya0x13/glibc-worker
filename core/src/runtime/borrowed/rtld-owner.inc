/* Frozen-load phase: one GNU owner holds a live handle and excludes *all*
   carrier entries, signal callbacks and other dlopen/dlclose operations.
   Published phase: no loader or registry writers until all readers retire. */
#include <gw-carrier-slots.h>

extern struct {
  uintptr_t physical, logical;
} __gw_trial_local_slots[GW_TRIAL_CARRIER_SLOTS] attribute_hidden;

static void *
trial_logical_tp (uintptr_t physical)
{
  if (physical != 0)
    for (size_t i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++)
      if (atomic_load_acquire (&__gw_trial_local_slots[i].physical) == physical)
        return (void *) __gw_trial_local_slots[i].logical;
  return NULL;
}

/* A caller must pin the corresponding live ELF module for the whole epoch.
   A bare modid is not a reference to a module across unload/reload. */
static struct link_map *
trial_module (size_t modid)
{
  if (modid == 0 || modid > atomic_load_relaxed (&GL(dl_tls_max_dtv_idx)))
    return NULL;
  struct dtv_slotinfo_list *list = GL(dl_tls_dtv_slotinfo_list);
  for (; list != NULL; list = atomic_load_acquire (&list->next))
    {
      if (modid < list->len)
        return atomic_load_relaxed (&list->slotinfo[modid].map);
      modid -= list->len;
    }
  return NULL;
}

/* Carrier reads use genuine GNU DTV entries. The owner never frees a block
   or replaces a DTV while carrier code can still use the address. */
static void *
trial_published_block (void *tp, size_t modid)
{
  dtv_t *dtv = GET_DTV (tp);
  if (modid == 0 || dtv == NULL || modid > dtv[-1].counter ||
      dtv[0].counter != atomic_load_acquire (&GL(dl_tls_generation)))
    return NULL;
  void *base = dtv[modid].pointer.val;
  return base == TLS_DTV_UNALLOCATED ? NULL : base;
}

int __gw_trial_tls_check (uintptr_t, size_t);
int __gw_trial_tls_prepare (uintptr_t, size_t);
extern int __gw_trial_tls_owner (void);

int
__gw_trial_tls_check (uintptr_t physical, size_t modid)
{
  void *tp = trial_logical_tp (physical);
  if (tp == NULL)
    return ESRCH;
  if (trial_module (modid) == NULL)
    return ENOENT;
  return trial_published_block (tp, modid) == NULL ? EAGAIN : 0;
}

int
__gw_trial_tls_prepare (uintptr_t physical, size_t modid)
{
  if (!__gw_trial_tls_owner ())
    return EPERM;
  void *tp = trial_logical_tp (physical);
  if (tp == NULL)
    return ESRCH;
  __rtld_lock_lock_recursive (GL(dl_load_tls_lock));
  struct link_map *map = trial_module (modid);
  int error = ENOENT;
  if (map != NULL && map->l_tls_blocksize != 0)
    {
      struct pthread *pd = (struct pthread *) tp - 1;
      size_t gen = atomic_load_acquire (&GL(dl_tls_generation));
      update_slotinfo_for (modid, gen, pd);
      dtv_t *dtv = GET_DTV (tp);
      if (modid <= dtv[-1].counter)
        {
          void *base = dtv[modid].pointer.val;
          if (base == NULL || base == TLS_DTV_UNALLOCATED)
            {
              tls_index ti = { .ti_module = modid, .ti_offset = 0 };
              tls_get_addr_tail_for (&ti, dtv, map, pd);
            }
          error = trial_published_block (tp, modid) == NULL ? EAGAIN : 0;
        }
      else
        error = ERANGE;
    }
  __rtld_lock_unlock_recursive (GL(dl_load_tls_lock));
  return error;
}
