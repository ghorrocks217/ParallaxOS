
#ifndef PROCESS_ELF_H
#define PROCESS_ELF_H

#include "memory/address_space.h"

#define ELF32_MAX_PAGES 128

typedef struct elf32_page {
    unsigned virtual_address;
    unsigned physical_address;
} elf32_page;

typedef struct elf32_image {
    unsigned entry;
    unsigned page_count;
    elf32_page pages[ELF32_MAX_PAGES];
} elf32_image;

#ifdef __cplusplus
extern "C" {
#endif

int elf32_load(
    const char *path,
    address_space *space,
    elf32_image *image
);

void elf32_unload(
    address_space *space,
    elf32_image *image
);

#ifdef __cplusplus
}
#endif

#endif
