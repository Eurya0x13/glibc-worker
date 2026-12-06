#define _GNU_SOURCE
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include "loader_image.h"
#include "arch.h"
#include "loader_auxv.h"
#include "loader_plan.h"

enum { BOOTSTRAP_AUX_CAPACITY = 24 };

_Static_assert(GW_BOOTSTRAP_PHDR_CAPACITY == 64 &&
                   sizeof(struct gw_bootstrap_segment) == 48 &&
                   offsetof(struct gw_bootstrap_plan, segments) == 16,
               "Zig bootstrap planner ABI");
_Static_assert(PROT_READ == 1 && PROT_WRITE == 2 && PROT_EXEC == 4,
               "Linux bootstrap protections");

static void die(const char *msg) {
  perror(msg);
  exit(1);
}

static uintptr_t down(uintptr_t n, size_t a) {
  return n & ~(uintptr_t)(a - 1);
}

static uintptr_t up(uintptr_t n, size_t a) {
  return (n + a - 1) & ~(uintptr_t)(a - 1);
}

static int read_headers(int fd, uint64_t size, Elf64_Ehdr *eh, Elf64_Phdr *ph) {
  if (pread(fd, eh, sizeof *eh, 0) != sizeof *eh ||
      memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
      eh->e_ident[EI_CLASS] != ELFCLASS64 ||
      eh->e_ident[EI_DATA] != ELFDATA2LSB || eh->e_machine != GW_ELF_MACHINE ||
      eh->e_phentsize != sizeof *ph || !eh->e_phnum ||
      eh->e_phnum > GW_BOOTSTRAP_PHDR_CAPACITY) {
    return ENOEXEC;
  }

  size_t bytes = eh->e_phnum * sizeof *ph;
  if (eh->e_phoff > size || bytes > size - eh->e_phoff ||
      pread(fd, ph, bytes, eh->e_phoff) != (ssize_t)bytes) {
    return ENOEXEC;
  }
  return 0;
}

int gw_bootstrap_check_program(const char *path) {
  if (!path) {
    return EINVAL;
  }

  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return errno;
  }

  struct stat status;
  Elf64_Ehdr eh;
  Elf64_Phdr ph[GW_BOOTSTRAP_PHDR_CAPACITY];
  int error = fstat(fd, &status) ? errno : 0;
  if (!error) {
    error = S_ISREG(status.st_mode) ? read_headers(fd, status.st_size, &eh, ph)
                                    : ENOEXEC;
  }
  close(fd);
  if (error) {
    return error;
  }

  if (!eh.e_entry || (eh.e_type != ET_EXEC && eh.e_type != ET_DYN)) {
    return ENOEXEC;
  }

  int interpreter = 0, executable_entry = 0;
  for (unsigned i = 0; i < eh.e_phnum; ++i) {
    interpreter |= ph[i].p_type == PT_INTERP;
    executable_entry |= ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X) &&
                        eh.e_entry >= ph[i].p_vaddr &&
                        eh.e_entry - ph[i].p_vaddr < ph[i].p_filesz;
  }
  return interpreter && executable_entry ? 0 : ENOEXEC;
}

static int check_note_segment(int fd, const Elf64_Phdr *ph, uint64_t size,
                              const char owner[4], Elf64_Word type,
                              Elf64_Word expected) {
  if (ph->p_offset > size || ph->p_filesz > size - ph->p_offset) {
    return ENOEXEC;
  }

  uint64_t end = ph->p_offset + ph->p_filesz;
  for (uint64_t pos = ph->p_offset; pos < end;) {
    Elf64_Nhdr note;
    if (end - pos < sizeof note ||
        pread(fd, &note, sizeof note, pos) != sizeof note) {
      return ENOEXEC;
    }
    pos += sizeof note;
    uint64_t length = up(note.n_namesz, 4) + up(note.n_descsz, 4);
    if (length > end - pos) {
      return ENOEXEC;
    }
    if (note.n_type == type && note.n_namesz == 4 &&
        note.n_descsz == sizeof expected) {
      struct {
        char owner[4];
        Elf64_Word word;
      } payload;

      if (pread(fd, &payload, sizeof payload, pos) != sizeof payload) {
        return ENOEXEC;
      }
      if (!memcmp(owner, payload.owner, sizeof payload.owner)) {
        return payload.word == expected ? 0 : ELIBBAD;
      }
    }
    pos += length;
  }
  return ENOENT;
}

int gw_bootstrap_open_note(const char *path, const char owner[4],
                           Elf64_Word type, Elf64_Word expected, int *out) {
  if (!path || !owner || !out) {
    return EINVAL;
  }

  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return errno;
  }

  struct stat status;
  int error = fstat(fd, &status) ? errno : 0;
  Elf64_Ehdr eh;
  Elf64_Phdr ph[GW_BOOTSTRAP_PHDR_CAPACITY];
  if (!error) {
    error = S_ISREG(status.st_mode) ? read_headers(fd, status.st_size, &eh, ph)
                                    : ENOEXEC;
  }
  if (!error && eh.e_type != ET_DYN && eh.e_type != ET_EXEC) {
    error = ENOEXEC;
  }
  if (!error) {
    error = ENOENT;
    for (unsigned i = 0; i < eh.e_phnum && error == ENOENT; ++i) {
      /* GNU property notes can have eight-byte alignment. The service
       * identity is a separate four-byte-aligned ELF note. */
      if (ph[i].p_type == PT_NOTE && ph[i].p_align <= 4) {
        error = check_note_segment(fd, &ph[i], status.st_size, owner, type,
                                   expected);
      }
    }
  }
  if (error) {
    close(fd);
    return error == ENOENT ? ELIBBAD : error;
  }
  *out = fd;
  return 0;
}

/* Bootstrap mapper for ONE pinned ld.so only. No dynamic section processing,
   relocations, symbol lookup, DSO loading or TLS implementation lives here. */
int gw_bootstrap_map_checked(const char *path, struct gw_bootstrap_image *out) {
  if (!path || !out) {
    return EINVAL;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return errno;
  }
  struct stat st;
  if (fstat(fd, &st)) {
    int error = errno;
    close(fd);
    return error;
  }
  void *mapping = MAP_FAILED;
  size_t mapped_size = 0;
  int error = ENOEXEC;

  Elf64_Ehdr e;
  Elf64_Phdr headers[GW_BOOTSTRAP_PHDR_CAPACITY];
  struct gw_bootstrap_plan plan;
  long page_size = sysconf(_SC_PAGESIZE);
  if (st.st_size < 0 || page_size <= 0 ||
      read_headers(fd, st.st_size, &e, headers) ||
      gw_bootstrap_plan(&e, headers, st.st_size, (size_t)page_size, &plan)) {
    goto fail;
  }

  char *base = mmap(NULL, plan.mapped_size, PROT_NONE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) {
    error = errno;
    goto fail;
  }

  mapping = base;
  mapped_size = plan.mapped_size;
  for (size_t i = 0; i < plan.count; i++) {
    const struct gw_bootstrap_segment *segment = &plan.segments[i];
    char *start = base + segment->page_offset;
    if (mmap(start, segment->page_size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
      error = errno;
      goto fail;
    }
    if (pread(fd, base + segment->image_offset, segment->file_size,
              segment->file_offset) != (ssize_t)segment->file_size) {
      goto fail;
    }

    __builtin___clear_cache(start, start + segment->page_size);
    if (mprotect(start, segment->page_size, segment->protection)) {
      error = errno;
      goto fail;
    }
  }

  close(fd);
  *out = (struct gw_bootstrap_image){.base = base,
                                     .entry = base + e.e_entry,
                                     .size = mapped_size,
                                     .eh = e,
                                     .device = st.st_dev,
                                     .inode = st.st_ino};
  return 0;
fail:
  if (mapping != MAP_FAILED) {
    munmap(mapping, mapped_size);
  }
  close(fd);
  return error;
}

struct gw_bootstrap_image gw_bootstrap_map(const char *path) {
  struct gw_bootstrap_image image;
  int error = gw_bootstrap_map_checked(path, &image);
  if (error) {
    errno = error;
    die("map loader");
  }
  return image;
}

/* Pushes s (with its NUL) down from the cursor and returns its address.
 * The cursor only decreases, so strings handed out earlier sit at higher
 * addresses and stay valid while later stack data is added below them. */
static uintptr_t copy_string(uintptr_t *cursor, const char *s) {
  size_t n = strlen(s) + 1;
  *cursor -= n;
  memcpy((void *)*cursor, s, n);
  return *cursor;
}

/* Validate every argument and the worst-case auxv/alignment budget before
   touching caller memory. String inputs must remain stable during the call. */
static int validate_stack(void *stack, size_t size, char **args, size_t argc) {
  if (!(stack && args && argc >= 1 && argc <= 16)) {
    return EINVAL;
  }
  if (!((uintptr_t)stack <= UINTPTR_MAX - size)) {
    return EINVAL;
  }

  const size_t reserved = 4096;
  const size_t words = 1 + argc + 1 + 2 + 1 + BOOTSTRAP_AUX_CAPACITY * 2;
  const size_t frame = words * sizeof(uintptr_t) + 16 + 15;
  if (!(size >= reserved && size - reserved >= frame)) {
    return EINVAL;
  }
  size_t remaining = size - reserved - frame;

  const char *fixed[] = {"LC_ALL=C", "GLIBC_TUNABLES=glibc.pthread.rseq=0",
                         GW_ARCH_PLATFORM};
  for (size_t i = 0; i < argc + 3; i++) {
    const char *text = i < argc ? args[i] : fixed[i - argc];
    if (!(text != NULL)) {
      return EINVAL;
    }
    size_t length = strnlen(text, remaining);
    if (!(length < remaining)) {
      return EINVAL;
    }
    remaining -= length + 1;
  }
  return 0;
}

/* Builds the initial frame top-down: strings, 16 AT_RANDOM bytes, then the
 * argc/argv/envp/auxv word block, ending at a 16-byte-aligned sp. The
 * stack region must be writable for its whole extent. Prevalidation
 * keeps at least 4 KiB of the region unused below sp, room for the
 * loader's earliest call frames. */
int gw_bootstrap_stack_checked(struct gw_bootstrap_image l, void *stack,
                               size_t size, char **args, size_t argc,
                               void **out) {
  if (!out || !l.base || !l.entry) {
    return EINVAL;
  }
  int error = validate_stack(stack, size, args, argc);
  if (error) {
    return error;
  }
  unsigned char entropy[16];
  size_t filled = 0;
  while (filled < sizeof entropy) {
    ssize_t nread = getrandom(entropy + filled, sizeof entropy - filled, 0);
    if (nread < 0 && errno == EINTR) {
      continue;
    }
    if (nread <= 0) {
      return nread < 0 ? errno : EIO;
    }
    filled += (size_t)nread;
  }
  uintptr_t cur = (uintptr_t)stack + size, av[16], env[3];

  for (size_t i = 0; i < argc; i++) {
    av[i] = copy_string(&cur, args[i]);
  }
  env[0] = copy_string(&cur, "LC_ALL=C");
  env[1] = copy_string(&cur, "GLIBC_TUNABLES=glibc.pthread.rseq=0");
  uintptr_t platform = copy_string(&cur, GW_ARCH_PLATFORM);

  cur -= 16;
  uintptr_t random = cur;
  memcpy((void *)random, entropy, sizeof entropy);

  Elf64_auxv_t aux[BOOTSTRAP_AUX_CAPACITY];
  size_t n = 0;
#define AUX(k, v) \
  (aux[n++] = (Elf64_auxv_t){.a_type = (k), .a_un.a_val = (uintptr_t)(v)})
  AUX(AT_PHDR, (char *)l.base + l.eh.e_phoff);
  AUX(AT_PHENT, sizeof(Elf64_Phdr));
  AUX(AT_PHNUM, l.eh.e_phnum);
  AUX(AT_ENTRY, l.entry);
  AUX(AT_BASE, 0);
  AUX(AT_PAGESZ, getauxval(AT_PAGESZ));
  AUX(AT_UID, getuid());
  AUX(AT_EUID, geteuid());
  AUX(AT_GID, getgid());
  AUX(AT_EGID, getegid());
  AUX(AT_SECURE, 0);
  AUX(AT_HWCAP, getauxval(AT_HWCAP));
  AUX(AT_HWCAP2, getauxval(AT_HWCAP2));
  AUX(AT_CLKTCK, getauxval(AT_CLKTCK));
  AUX(AT_SYSINFO_EHDR, getauxval(AT_SYSINFO_EHDR));
  AUX(AT_PLATFORM, platform);
  AUX(AT_RANDOM, random);
  AUX(AT_EXECFN, av[0]);
  AUX(GW_AT_LOADER_DEV, l.device);
  AUX(GW_AT_LOADER_INO, l.inode);
  AUX(AT_NULL, 0);
#undef AUX

  size_t words = 1 + argc + 1 + 2 + 1 + n * 2;
  uintptr_t *sp = (uintptr_t *)down(cur - words * sizeof(uintptr_t), 16),
            *w = sp;

  *w++ = argc;
  for (size_t i = 0; i < argc; i++) {
    *w++ = av[i];
  }
  *w++ = 0;
  *w++ = env[0];
  *w++ = env[1];
  *w++ = 0;
  memcpy(w, aux, n * sizeof *aux);

  *out = sp;
  return 0;
}

void *gw_bootstrap_stack(struct gw_bootstrap_image image, void *stack,
                         size_t size, char **args, size_t argc) {
  void *sp;
  int error = gw_bootstrap_stack_checked(image, stack, size, args, argc, &sp);
  if (error) {
    errno = error;
    die("build Guest stack");
  }
  return sp;
}
