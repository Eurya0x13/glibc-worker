#define _GNU_SOURCE
#include "loader_image.h"
#include "loader_plan.h"
#include "arch.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned reservations, protect_calls;
static int reject_protection;
static void *reserved;

void *__real_mmap(void *, size_t, int, int, int, off_t);
int __real_mprotect(void *, size_t, int);

void *__wrap_mmap(void *address, size_t size, int protection, int flags, int fd,
                  off_t offset) {
  void *mapped = __real_mmap(address, size, protection, flags, fd, offset);
  if (protection == PROT_NONE && !(flags & MAP_FIXED)) {
    reservations++;
    reserved = mapped;
  }
  return mapped;
}

int __wrap_mprotect(void *address, size_t size, int protection) {
  protect_calls++;
  if (reject_protection && protect_calls == 2) {
    errno = EACCES;
    return -1;
  }
  return __real_mprotect(address, size, protection);
}

static unsigned file_descriptors(void) {
  DIR *dir = opendir("/proc/self/fd");
  assert(dir);
  unsigned count = 0;
  while (readdir(dir)) {
    ++count;
  }
  assert(!closedir(dir));
  return count;
}

static void mapped_page_granules(void) {
  const Elf64_Ehdr header = {
      .e_type = ET_DYN, .e_entry = 256, .e_phoff = sizeof header, .e_phnum = 2};
  const size_t granules[] = {4096, 16384, 65536};
  for (size_t i = 0; i < sizeof granules / sizeof granules[0]; i++) {
    const size_t page = granules[i];
    const size_t second_page = 65536 + page;
    const Elf64_Phdr segments[] = {{.p_type = PT_LOAD,
                                    .p_flags = PF_R | PF_X,
                                    .p_filesz = 512,
                                    .p_memsz = 65536},
                                   {.p_type = PT_LOAD,
                                    .p_flags = PF_R | PF_W,
                                    .p_offset = 512,
                                    .p_vaddr = second_page + 7,
                                    .p_filesz = 16,
                                    .p_memsz = 17}};
    struct gw_bootstrap_plan output;
    assert(!gw_bootstrap_plan(&header, segments, 1024, page, &output));
    assert(output.count == 2 && output.mapped_size == 65536 + 2 * page);
    assert(output.segments[0].protection == (PROT_READ | PROT_EXEC));
    assert(output.segments[1].page_offset == second_page);
    assert(output.segments[1].page_size == page);
    assert(output.segments[1].image_offset == second_page + 7);
    assert(output.segments[1].file_offset == 512 &&
           output.segments[1].file_size == 16);
    assert(output.segments[1].protection == (PROT_READ | PROT_WRITE));
  }
}

static void validated_artifacts(int fd, const char *path, Elf64_Ehdr header) {
  const Elf64_Word note_type = 0x4757;
  const char owner[4] = {'G', 'W', 'T', 0};

  struct {
    Elf64_Nhdr header;
    char owner[4];
    Elf64_Word identity;
  } note = {{4, sizeof(Elf64_Word), note_type}, {'G', 'W', 'T', 0}, 71};

  Elf64_Phdr programs[] = {
      {.p_type = PT_LOAD, .p_flags = PF_X, .p_filesz = 512},
      {.p_type = PT_INTERP},
      {.p_type = PT_NOTE, .p_align = 8, .p_offset = UINT64_MAX},
      {.p_type = PT_NOTE,
       .p_align = 4,
       .p_offset = 512,
       .p_filesz = sizeof note}};
  header.e_phnum = sizeof programs / sizeof programs[0];
  assert(pwrite(fd, &header, sizeof header, 0) == sizeof header);
  assert(pwrite(fd, programs, sizeof programs, header.e_phoff) ==
         sizeof programs);
  assert(pwrite(fd, &note, sizeof note, programs[3].p_offset) == sizeof note);

  assert(!gw_bootstrap_check_program(path));
  const unsigned before = file_descriptors();
  int admitted = -1;
  assert(!gw_bootstrap_open_note(path, owner, note_type, note.identity,
                                 &admitted));
  struct stat first, second;
  assert(!fstat(fd, &first) && !fstat(admitted, &second));
  assert(first.st_dev == second.st_dev && first.st_ino == second.st_ino);
  assert(!close(admitted));

  admitted = -1;
  assert(gw_bootstrap_open_note(path, "ALT", note_type, note.identity,
                                &admitted) == ELIBBAD);
  assert(gw_bootstrap_open_note(path, owner, note_type, note.identity + 1,
                                &admitted) == ELIBBAD);
  note.header.n_namesz = UINT32_MAX;
  assert(pwrite(fd, &note, sizeof note, programs[3].p_offset) == sizeof note);
  assert(gw_bootstrap_open_note(path, owner, note_type, note.identity,
                                &admitted) == ENOEXEC);
  programs[3].p_offset = UINT64_MAX - 1;
  programs[0].p_filesz =
      header.e_entry; /* Entry must be inside executable bytes. */
  assert(pwrite(fd, programs, sizeof programs, header.e_phoff) ==
         sizeof programs);
  assert(gw_bootstrap_open_note(path, owner, note_type, note.identity,
                                &admitted) == ENOEXEC);
  assert(gw_bootstrap_check_program(path) == ENOEXEC);

  header.e_phoff = UINT64_MAX - 1;
  assert(pwrite(fd, &header, sizeof header, 0) == sizeof header);
  assert(gw_bootstrap_open_note(path, owner, note_type, note.identity,
                                &admitted) == ENOEXEC);
  assert(gw_bootstrap_check_program(path) == ENOEXEC);
  assert(admitted == -1 && file_descriptors() == before);
}

int main(void) {
  mapped_page_granules();

  struct gw_bootstrap_image image, untouched;
  memset(&image, 0x5a, sizeof image);
  untouched = image;
  assert(gw_bootstrap_map_checked(NULL, &image) == EINVAL);
  assert(gw_bootstrap_map_checked("/gw-no-such-loader", &image) == ENOENT);
  assert(!memcmp(&image, &untouched, sizeof image));
  char filename[] = "/tmp/gw-bootstrap-checked-XXXXXX";
  int fd = mkstemp(filename);
  assert(fd >= 0);
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  Elf64_Ehdr eh = {.e_type = ET_DYN,
                   .e_machine = GW_ELF_MACHINE,
                   .e_entry = 256,
                   .e_phoff = sizeof eh,
                   .e_phentsize = sizeof(Elf64_Phdr),
                   .e_phnum = 2};
  memcpy(eh.e_ident, ELFMAG, SELFMAG);
  eh.e_ident[EI_CLASS] = ELFCLASS64;
  eh.e_ident[EI_DATA] = ELFDATA2LSB;
  Elf64_Phdr segments[] = {{.p_type = PT_LOAD,
                            .p_flags = PF_R | PF_X,
                            .p_filesz = 512,
                            .p_memsz = page},
                           {.p_type = PT_LOAD,
                            .p_flags = PF_R | PF_W | PF_X,
                            .p_vaddr = page,
                            .p_offset = 512,
                            .p_filesz = 64,
                            .p_memsz = page}};
  assert(!ftruncate(fd, 1024));
  assert(pwrite(fd, &eh, sizeof eh, 0) == sizeof eh);
  assert(pwrite(fd, segments, sizeof segments, sizeof eh) == sizeof segments);
  unsigned before = file_descriptors();
  for (int i = 0; i < 1000; ++i) {
    /* Reject W|X in the plan before even reserving the mapping. */
    assert(gw_bootstrap_map_checked(filename, &image) == ENOEXEC);
    assert(!memcmp(&image, &untouched, sizeof image));
  }
  assert(!reservations && !protect_calls && file_descriptors() == before);
  segments[1].p_flags = PF_R | PF_W;

  const Elf64_Phdr invalid[] = {{.p_type = PT_LOAD,
                                 .p_flags = PF_R,
                                 .p_vaddr = page / 2,
                                 .p_offset = 512,
                                 .p_filesz = 64,
                                 .p_memsz = page},
                                {.p_type = PT_LOAD,
                                 .p_flags = PF_R,
                                 .p_vaddr = page,
                                 .p_offset = UINT64_MAX - 1,
                                 .p_filesz = 64,
                                 .p_memsz = page},
                                {.p_type = PT_LOAD,
                                 .p_flags = PF_R,
                                 .p_vaddr = UINT64_MAX - 1,
                                 .p_offset = 512,
                                 .p_filesz = 64,
                                 .p_memsz = page}};
  for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
    size_t offset = sizeof eh + sizeof segments[0];
    assert(pwrite(fd, &invalid[i], sizeof invalid[i], offset) ==
           sizeof invalid[i]);
    assert(gw_bootstrap_map_checked(filename, &image) == ENOEXEC);
    assert(!memcmp(&image, &untouched, sizeof image));
  }
  assert(!reservations && !protect_calls && file_descriptors() == before);
  assert(pwrite(fd, segments, sizeof segments, sizeof eh) == sizeof segments);

  /* After a valid plan, an OS protection error must unwind both mappings. */
  reject_protection = 1;
  assert(gw_bootstrap_map_checked(filename, &image) == EACCES);
  assert(protect_calls == 2 && reservations == 1 && reserved != MAP_FAILED);
  unsigned char residency[2];
  assert(mincore(reserved, 2 * page, residency) == -1 && errno == ENOMEM);
  assert(!memcmp(&image, &untouched, sizeof image));
  assert(file_descriptors() == before);

  reject_protection = 0;
  assert(!gw_bootstrap_map_checked(filename, &image));
  assert(image.size == 2 * page);
  assert(image.entry == (char *)image.base + eh.e_entry);

  struct stat st;
  assert(!fstat(fd, &st));
  assert(image.device == st.st_dev && image.inode == st.st_ino);

  assert(!munmap(image.base, image.size));
  validated_artifacts(fd, filename, eh);
  assert(!close(fd));
  assert(!unlink(filename));

  unsigned char stack[16384];
  memset(stack, 0x5a, sizeof stack);
  void *sp = (void *)1;
  char *args[] = {NULL};
  assert(gw_bootstrap_stack_checked(image, stack, sizeof stack, args, 1, &sp) ==
         EINVAL);
  assert(sp == (void *)1);
  for (size_t i = 0; i < sizeof stack; ++i) {
    assert(stack[i] == 0x5a);
  }
  puts(
      "{\"result\":\"PASS\",\"failed_maps\":1004,\"checked_errors\":true,"
      "\"page_granules\":[4096,16384,65536],\"preflight_rejection\":true,"
      "\"descriptor_note_bounds\":true,"
      "\"protection_failure_unmapped\":true}");
  return 0;
}
