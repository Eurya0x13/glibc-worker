#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include "loader_backend.h"

_Static_assert(GW_BOOTSTRAP_PHDR_CAPACITY == 64 &&
                   sizeof(struct gw_bootstrap_segment) == 48 &&
                   offsetof(struct gw_bootstrap_plan, segments) == 16,
               "Zig bootstrap planner ABI");
_Static_assert(sizeof(struct gw_bootstrap_image) == 104 &&
                   offsetof(struct gw_bootstrap_image, eh) == 24 &&
                   sizeof(struct gw_bootstrap_file) == 40 &&
                   offsetof(struct gw_bootstrap_file, read_at) == 32,
               "Zig bootstrap ELF ABI");
_Static_assert(sizeof(struct gw_bootstrap_stack_values) == 88 &&
                   offsetof(struct gw_bootstrap_stack_values, entropy) == 72,
               "Zig bootstrap stack ABI");
_Static_assert(PROT_READ == 1 && PROT_WRITE == 2 && PROT_EXEC == 4,
               "Linux bootstrap protections");

static void die(const char *message) {
  perror(message);
  exit(1);
}

static int read_at(int fd, void *out, size_t length, uint64_t offset) {
  return pread(fd, out, length, (off_t)offset) == (ssize_t)length;
}

/* Every validator and the mapper continue using this same descriptor.
   Nonblocking open also lets fstat reject non-regular inputs such as FIFOs. */
static int open_file(const char *path, struct gw_bootstrap_file *file) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return errno;
  }

  struct stat status;
  int error = fstat(fd, &status) ? errno : 0;
  if (!error && (!S_ISREG(status.st_mode) || status.st_size < 0)) {
    error = ENOEXEC;
  }
  if (error) {
    close(fd);
    return error;
  }

  *file = (struct gw_bootstrap_file){.fd = fd,
                                     .size = (uint64_t)status.st_size,
                                     .device = status.st_dev,
                                     .inode = status.st_ino,
                                     .read_at = read_at};
  return 0;
}

int gw_bootstrap_check_program(const char *path) {
  if (!path) {
    return EINVAL;
  }

  struct gw_bootstrap_file file;
  int error = open_file(path, &file);
  if (error) {
    return error;
  }

  error = gw_bootstrap_program(&file);
  close(file.fd);
  return error;
}

int gw_bootstrap_open_note(const char *path, const char owner[4],
                           Elf64_Word type, Elf64_Word expected, int *out) {
  if (!path || !owner || !out) {
    return EINVAL;
  }

  struct gw_bootstrap_file file;
  int error = open_file(path, &file);
  if (error) {
    return error;
  }

  error = gw_bootstrap_note(&file, owner, type, expected);
  if (error) {
    close(file.fd);
    return error;
  }

  *out = file.fd;
  return 0;
}

static int reserve_image(size_t size, void **out) {
  void *base = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) {
    return errno;
  }
  *out = base;
  return 0;
}

static int install_segment(const struct gw_bootstrap_file *file, void *base,
                           const struct gw_bootstrap_segment *segment) {
  char *start = (char *)base + segment->page_offset;
  if (mmap(start, segment->page_size, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    return errno;
  }

  if (!file->read_at(file->fd, (char *)base + segment->image_offset,
                     segment->file_size, segment->file_offset)) {
    return ENOEXEC;
  }

  __builtin___clear_cache(start, start + segment->page_size);
  return mprotect(start, segment->page_size, segment->protection) ? errno : 0;
}

static void release_image(void *base, size_t size) {
  munmap(base, size);
}

/* One pinned ld.so only. ld.so owns relocations, DSO loading and Guest TLS. */
int gw_bootstrap_map_checked(const char *path, struct gw_bootstrap_image *out) {
  if (!path || !out) {
    return EINVAL;
  }

  struct gw_bootstrap_file file;
  int error = open_file(path, &file);
  if (error) {
    return error;
  }

  static const struct gw_bootstrap_mapper mapper = {.reserve = reserve_image,
                                                    .install = install_segment,
                                                    .release = release_image};
  long page_size = sysconf(_SC_PAGESIZE);
  error = page_size > 0
              ? gw_bootstrap_map_image(&file, (size_t)page_size, &mapper, out)
              : ENOEXEC;

  close(file.fd);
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

/* Called only after Zig has checked the writable stack and all arguments. */
static int read_stack_values(struct gw_bootstrap_stack_values *values) {
  size_t filled = 0;
  while (filled < sizeof values->entropy) {
    ssize_t count =
        getrandom(values->entropy + filled, sizeof values->entropy - filled, 0);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return count < 0 ? errno : EIO;
    }
    filled += (size_t)count;
  }

  values->page_size = getauxval(AT_PAGESZ);
  values->uid = getuid();
  values->euid = geteuid();
  values->gid = getgid();
  values->egid = getegid();
  values->hwcap = getauxval(AT_HWCAP);
  values->hwcap2 = getauxval(AT_HWCAP2);
  values->clock_ticks = getauxval(AT_CLKTCK);
  values->vdso = getauxval(AT_SYSINFO_EHDR);
  return 0;
}

int gw_bootstrap_stack_checked(struct gw_bootstrap_image image, void *stack,
                               size_t size, char **args, size_t argc,
                               void **out) {
  return gw_bootstrap_build_stack(&image, stack, size, args, argc,
                                  read_stack_values, out);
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
