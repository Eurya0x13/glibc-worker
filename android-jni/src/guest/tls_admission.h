#ifndef GW_TLS_ADMISSION_H
#define GW_TLS_ADMISSION_H
#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)
int gw_tls_admit_elf(uintptr_t, const Elf64_Phdr *, size_t, int);
#pragma GCC visibility pop
#endif
