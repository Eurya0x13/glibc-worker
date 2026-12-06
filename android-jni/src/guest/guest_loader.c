#define _GNU_SOURCE
#include <jni.h>
#include <errno.h>
#include <ffi.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "full_bridge.h"
#include "native_plan.h"
#include "typed_native.h"
#include "guest_internal.h"
#ifdef GW_JNI_BORROWED_SERVICE
#include "tls_admission.h"
#endif
#ifdef GW_DOMAIN_NONLOCAL
#include <setjmp.h>
#include "domain_unwind.h"
#include "domain_jump.h"
#include "nonlocal-mask.h"
extern uint64_t gw_domain_execution_mask(void);
extern int gw_domain_native_enter(void);
extern void gw_domain_native_leave(int, int);
extern int gw_domain_guest_active(void);
#endif

/* One slot per guest image, indexed by the low byte of the module id. The
   slot is claimed under modules_lock before dlopen runs so two loads of the
   same id cannot both proceed; the lock is never held across dlopen/dlclose
   or JNI_OnLoad, which may re-enter the bridge as nested JNI calls. */
struct guest_module {
  uint64_t id;
  void *handle;
  struct link_map *map;
  uint64_t serial;
  jint (*on_load)(JavaVM *, void *);
  void (*on_unload)(JavaVM *, void *);
  int committed, unload_prepared;
};
static struct guest_module modules[FB_MODULES];
static struct native_plan_cache native_plans;
static pthread_mutex_t modules_lock = PTHREAD_MUTEX_INITIALIZER;

static int code_origin(void *owner, const void *address,
                       struct link_map **provider, uint64_t *serial) {
  typedef int (*origin_fn)(void *, const void *, struct link_map **,
                           uint64_t *);
  static _Atomic(origin_fn) discover;
  origin_fn fn = atomic_load_explicit(&discover, memory_order_relaxed);
  if (!fn) {
    fn = (origin_fn)dlvsym(RTLD_DEFAULT, "__gw_domain_code_origin",
                           "GLIBC_PRIVATE");
    if (!fn) {
      return FB_CODE_UNKNOWN;
    }
    atomic_store_explicit(&discover, fn, memory_order_relaxed);
  }
  return fn(owner, address, provider, serial);
}

#ifdef GW_JNI_BORROWED_SERVICE
struct tls_finding {
  uintptr_t probe;
  int error, root;
  char image[192];
};

struct tls_audit {
  struct tls_finding *findings;
  size_t count;
  uintptr_t root, facade;
};

static int scan_tls_image(struct dl_phdr_info *info, size_t size,
                          void *opaque) {
  (void)size;
  struct tls_audit *audit = opaque;
  uintptr_t probe = 0;
  int facade = 0;
  for (Elf64_Half i = 0; i < info->dlpi_phnum; i++) {
    const Elf64_Phdr *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X) || !ph->p_memsz) {
      continue;
    }
    uintptr_t begin = info->dlpi_addr + ph->p_vaddr;
    if (audit->facade && audit->facade - begin < ph->p_memsz) {
      facade = 1;
    }
    probe = begin;
  }

  int error = gw_tls_admit_elf(info->dlpi_addr, info->dlpi_phdr,
                               info->dlpi_phnum, facade);
  if (!error) {
    return 0;
  }

  struct tls_finding *grown =
      reallocarray(audit->findings, audit->count + 1, sizeof *grown);
  if (!grown) {
    return ENOMEM;
  }
  audit->findings = grown;
  struct tls_finding *finding = &grown[audit->count++];
  *finding = (struct tls_finding){
      .probe = probe, .error = error, .root = audit->root == info->dlpi_addr};
  snprintf(finding->image, sizeof finding->image, "%s", info->dlpi_name);
  return 0;
}

static void audit_borrowed_tls(struct fb_call *cmd, void *handle,
                               const struct link_map *map) {
  if (!map) {
    cmd->error = ENOEXEC;
    snprintf(cmd->diagnostic, sizeof cmd->diagnostic,
             "Cannot identify the Guest ELF dependency closure");
    return;
  }

  struct tls_audit audit = {.root = map->l_addr,
                            .facade = (uintptr_t)dlvsym(
                                handle, "__cxa_thread_atexit", "CXXABI_1.3.7")};
  int error = dl_iterate_phdr(scan_tls_image, &audit);

  /* The iterator holds the GNU loader's write lock. Resolve provenance
     afterwards, under its dependency lock, and inspect no saved pointers. */
  for (size_t i = 0; !error && i < audit.count; i++) {
    const struct tls_finding *finding = &audit.findings[i];
    struct link_map *provider = NULL;
    uint64_t serial = 0;
    int provenance =
        finding->probe
            ? code_origin(handle, (void *)finding->probe, &provider, &serial)
            : FB_CODE_UNKNOWN;
    if (finding->root || provenance != FB_CODE_INDEPENDENT) {
      error = finding->error;
      const char *reason = error == ENOTSUP
                               ? "C++ thread_local destructors are unsupported "
                                 "on a borrowed carrier"
                               : "Cannot audit the Guest ELF TLS imports";
      snprintf(cmd->diagnostic, sizeof cmd->diagnostic, "%s: %s", reason,
               finding->image);
    }
  }
  free(audit.findings);
  if (error && !cmd->diagnostic[0]) {
    snprintf(cmd->diagnostic, sizeof cmd->diagnostic,
             "Cannot allocate Guest ELF TLS audit");
  }
  cmd->error = error;
}
#endif

/* Open the image on the GNU loader thread. JNI initialization runs separately
 * because its Java calls must return through the calling carrier's context. */
static void open_image(struct fb_call *cmd, struct guest_module *module) {
  pthread_mutex_lock(&modules_lock);
  if (module->id) {
    pthread_mutex_unlock(&modules_lock);
    cmd->error = 1;
    return;
  }
  module->id = cmd->module;
  pthread_mutex_unlock(&modules_lock);

  const char *path = (const char *)cmd->args[0].l;
  void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    const char *diagnostic = dlerror();
    if (!diagnostic) {
      diagnostic = "Guest dlopen failed without a loader diagnostic";
    }
    if (snprintf(cmd->diagnostic, sizeof cmd->diagnostic, "%s", diagnostic) >=
        (int)sizeof cmd->diagnostic) {
      fprintf(stderr, "Guest dlopen: %s\n", diagnostic);
    }
    return;
  }

  struct link_map *map = NULL;
  dlinfo(handle, RTLD_DI_LINKMAP, &map);
  uint64_t serial = 0;
  const ElfW(Phdr) *phdr = NULL;
  int phnum = dlinfo(handle, RTLD_DI_PHDR, &phdr);
  for (int i = 0; map && i < phnum; i++) {
    if (phdr[i].p_type == PT_LOAD && (phdr[i].p_flags & PF_X) &&
        phdr[i].p_memsz) {
      struct link_map *identity = NULL;
      code_origin(handle, (void *)(map->l_addr + phdr[i].p_vaddr), &identity,
                  &serial);
      break;
    }
  }
  pthread_mutex_lock(&modules_lock);
  module->handle = handle;
  module->map = map;
  module->serial = serial;
  pthread_mutex_unlock(&modules_lock);
  Dl_info libc = {0};
  dladdr((void *)malloc, &libc);
  atomic_fetch_add(&G->image_opens, 1);
  dprintf(2,
          "GUEST_IMAGE_EVENT phase=open handle=%llx pid=%d tid=%ld image=%s "
          "libc=%s\n",
          (unsigned long long)module->id, getpid(), syscall(SYS_gettid),
          map ? map->l_name : path,
          libc.dli_fname ? libc.dli_fname : "UNKNOWN");
#ifdef GW_JNI_BORROWED_SERVICE
  audit_borrowed_tls(cmd, handle, map);
  if (cmd->error) {
    return; /* Still provisional: Host rolls back without calling JNI_OnLoad. */
  }
#endif
  module->on_load = dlsym(handle, "JNI_OnLoad");
  module->on_unload = dlsym(handle, "JNI_OnUnload");
}

static jint call_on_load(const struct guest_module *module) {
  /* JNI_OnLoad may re-enter the bridge with a deeper call slot. */
  gdepth++;
  jint version =
      module->on_load ? module->on_load(&fg_vm, NULL) : JNI_VERSION_1_1;
  gdepth--;
  return version;
}

static void call_on_unload(const struct guest_module *module) {
  gdepth++;
  if (module->on_unload) {
    module->on_unload(&fg_vm, NULL);
  }
  gdepth--;
}

static void close_image(struct fb_call *cmd, struct guest_module *module) {
  if (module->handle) {
    int rc = dlclose(module->handle);
    dprintf(2, "GUEST_IMAGE_EVENT phase=close handle=%llx rc=%d\n",
            (unsigned long long)module->id, rc);
    if (rc) {
      cmd->error = 12;
      snprintf(cmd->diagnostic, sizeof cmd->diagnostic, "%s", dlerror());
      return; /* Mapping state is uncertain: Host retains the record. */
    }
    atomic_fetch_add(&G->image_closes, 1);
  }

  pthread_mutex_lock(&modules_lock);
  memset(module, 0, sizeof *module);
  pthread_mutex_unlock(&modules_lock);
}

static struct fb_code_origin resolve_origin(const struct guest_module *owner,
                                            uintptr_t address) {
  struct fb_code_origin origin = {0};
  struct link_map *map = NULL;
  origin.retention = code_origin(owner ? owner->handle : NULL,
                                 (const void *)address, &map, &origin.serial);
  if (!map) {
    return origin;
  }

  pthread_mutex_lock(&modules_lock);
  for (int i = 0; i < FB_MODULES; i++) {
    if (modules[i].id && modules[i].map == map &&
        modules[i].serial == origin.serial) {
      origin.module = modules[i].id;
      break;
    }
  }
  pthread_mutex_unlock(&modules_lock);
  return origin;
}

/* Borrowed carriers dispatch JNI with the Host's TP installed. The real GNU
 * owner runs the ELF operations, including any constructors and destructors. */
void fg_elf_operation(struct fb_call *cmd) {
  if (cmd->op == FB_OWNER) {
    cmd->result.j = (jlong)resolve_origin(NULL, cmd->function).module;
    return;
  }
  int index = fb_module_index(cmd->module);
  if (cmd->op == FB_CODE_ORIGIN) {
    struct fb_code_origin *out = (struct fb_code_origin *)cmd->args[0].l;
    struct guest_module *owner = index < 0 ? NULL : &modules[index];
    if (!out || (cmd->module && (!owner || owner->id != cmd->module))) {
      cmd->error = EINVAL;
      return;
    }
    *out = resolve_origin(owner, cmd->function);
    return;
  }

  if (index < 0) {
    cmd->error = EINVAL;
    return;
  }
  struct guest_module *module = &modules[index];
  if (cmd->op == FB_LOAD) {
    open_image(cmd, module);
  } else if (cmd->op == FB_LOOKUP) {
    if (module->id != cmd->module) {
      cmd->error = EINVAL;
      return;
    }
    cmd->result.j =
        module->handle ? (jlong)(uintptr_t)dlsym(module->handle, cmd->sig) : 0;
    if (cmd->args[0].l && cmd->result.j) {
      *(struct fb_code_origin *)cmd->args[0].l =
          resolve_origin(module, (uintptr_t)cmd->result.j);
    }
  } else {
    close_image(cmd, module);
  }
}

#ifdef GW_DOMAIN_JNI
#define run_elf_operation gw_guest_elf_operation
#else
#define run_elf_operation fg_elf_operation
#endif

#ifdef GW_DOMAIN_NONLOCAL
/* The caller owns the prepared CIF and argument array across the landing. */
static void call_native_with_checkpoint(struct fb_call *cmd, ffi_cif *cif,
                                        void **args) {
  sigjmp_buf landing;
  struct gw_domain_native_checkpoint checkpoint = {.buffer = &landing,
                                                   .call = cmd};
  gw_domain_checkpoint_enter(&checkpoint);
  int domain = gw_domain_guest_active();
  volatile int previous_native = domain ? gw_domain_native_enter() : 0;
  /* Guest framework work is masked until its native landing and command
   * identity are both published. Unmask only for module execution. */
  if (sigsetjmp(landing, 0) == 0) {
    if (domain) {
      gw_nonlocal_mask_restore(gw_domain_execution_mask());
    }
    ffi_call(cif, (void (*)(void))cmd->function, &cmd->result, args);
    if (domain) {
      gw_domain_native_leave(previous_native, 1);
    }
  } else if (domain) {
    gw_domain_native_leave(previous_native, 0);
  }
  gw_domain_checkpoint_leave(&checkpoint);
}
#endif

/* Guest-side dispatcher for one posted fb_call. Runs on the worker that owns
   ctx[gid], so the plain (non-atomic) fields need no locking: the
   request/response sequence words are the only shared state, paired as an
   acquire here and a release before the completion notify. Every path exits
   through "done" to restore the caller's gmodule attribution. */
void fg_execute(struct fb_call *cmd) {
  int seq = atomic_load_explicit(&cmd->request, memory_order_acquire);
  if (seq == atomic_load_explicit(&cmd->response, memory_order_relaxed)) {
    return;
  }

#if GW_RPC_PROFILE
  unsigned handoff_depth = (unsigned)gdepth;
  struct gw_handoff_row *handoff = gw_rpc_peer_handoff((unsigned)gid);
  if (fb_native_operation(cmd->op) && handoff_depth < GW_HANDOFF_DEPTH) {
    gw_handoff_dispatch(handoff, handoff_depth);
  }
#endif

  cmd->result = (jvalue){0};
  cmd->error = 0;
  cmd->diagnostic[0] = 0;
  uint64_t previous = gmodule;
  gmodule = cmd->module;
  int index = fb_module_index(cmd->module);
  struct guest_module *m = index < 0 ? NULL : &modules[index];

  if (cmd->op == FB_OWNER || cmd->op == FB_CODE_ORIGIN) {
    run_elf_operation(cmd);
    goto done;
  }

  if (!m) {
    cmd->error = 7;
    goto done;
  }

  if (cmd->op == FB_LOAD) {
    /* The image stays provisional until the Host commits or rolls it back. */
    run_elf_operation(cmd);
    if (!cmd->error) {
      cmd->result.i = m->handle ? call_on_load(m) : JNI_ERR;
    }
  } else {
    if (m->id != cmd->module) {
      cmd->error = 8;
      goto done;
    }

    void *handle = m->handle;
    if (cmd->op == FB_COMMIT_LOAD) {
      if (handle && !m->committed) {
        m->committed = 1;
        atomic_fetch_add(&G->loads, 1);
      } else {
        cmd->error = 6;
      }

    } else if (cmd->op == FB_PREPARE_UNLOAD) {
      if (!handle || !m->committed || m->unload_prepared) {
        cmd->error = 11;
        goto done;
      }
      /* Invoke OnUnload while the image stays mapped. Host unregisters VM
         entries before allowing the separate final dlclose command. */
      m->unload_prepared = 1;
      call_on_unload(m);
    } else if (cmd->op == FB_ABORT_LOAD || cmd->op == FB_UNLOAD) {
      /* Abort never runs OnUnload. The new Host prepares unload separately;
         the inline path only supports the legacy command ordering. A failed
         dlclose retains this record and makes the Host quarantine the bridge.
       */
      if (cmd->op == FB_UNLOAD && handle && !m->unload_prepared) {
        call_on_unload(m);
      }

      run_elf_operation(cmd);
    } else if (cmd->op == FB_LOOKUP) {
      run_elf_operation(cmd);

    } else if (fb_native_operation(cmd->op)) {
      /* Both call paths use args[0] for the receiver and args[1..] for the
         declared parameters. Only the general path needs a Guest CIF. */
      if (!handle) {
        cmd->error = 9;
        goto done;
      }

      GW_RPC_SCOPE(prepare, GW_RPC_GUEST_NATIVE_PREPARE, -1);
      struct native_plan scratch, *plan = NULL;
      JNIEnv *env = &fg_env;
      void *args[FB_ARGS + 2];
      if (cmd->op == FB_NATIVE) {
        cmd->error = lookup_native_layout(&native_plans, &cmd->native_plan,
                                          &scratch, &plan);
        if (cmd->error) {
          GW_RPC_SCOPE_END(prepare);
          goto done;
        }

        args[0] = &env;
        for (unsigned i = 1; i < plan->cif.nargs; i++) {
          args[i] = &cmd->args[i - 1];
        }
      }

      gdepth++;
      /* Track the deepest bridge nesting reached; diagnostic only. */
      int old = atomic_load(&G->max_depth);
      while (old < gdepth &&
             !atomic_compare_exchange_weak(&G->max_depth, &old, gdepth)) {
      }
      GW_RPC_SCOPE_END(prepare);

      GW_RPC_SCOPE(execute, GW_RPC_GUEST_NATIVE_EXECUTE, -1);
#ifdef GW_DOMAIN_NONLOCAL
      if (plan) {
        call_native_with_checkpoint(cmd, &plan->cif, args);
      } else {
        cmd->error = 4;
      }
#else
      if (plan) {
        ffi_call(&plan->cif, (void (*)(void))cmd->function, &cmd->result, args);
      } else if (!gw_invoke_typed_native(cmd, env)) {
        cmd->error = 4;
      }
#endif
      GW_RPC_SCOPE_END(execute);
      gdepth--;
    } else {
      cmd->error = 10;
    }
  }

done:
  gmodule = previous;
  if (cmd->error) {
    atomic_fetch_add(&G->errors, 1);
  }

#if GW_RPC_PROFILE
  if (fb_native_operation(cmd->op) && handoff_depth < GW_HANDOFF_DEPTH) {
    gw_handoff_complete(handoff, handoff_depth);
  }
#endif

  /* The release publishes result/error/diagnostic before the wake below can
     make the Host observe the completed sequence number. */
  atomic_store_explicit(&cmd->response, seq, memory_order_release);
#ifdef GW_DOMAIN_JNI
  extern int gw_domain_guest_active(void);
  if (!gw_domain_guest_active()) {
#endif
    fb_event_notify(&fb_context_at(G, gid)->host_event);
#ifdef GW_DOMAIN_JNI
  }
#endif
}
