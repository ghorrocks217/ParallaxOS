
#include "process/elf.h"
#include "fs/vfs.h"

extern "C" {
    unsigned pmm_alloc(void);
    void pmm_free(unsigned address);
    void kprintf(const char *format, ...);
}

#define ELF_PAGE_SIZE       4096u
#define ELF_USER_MIN        0x00400000u
#define ELF_USER_MAX        0xB0000000u

#define ELF_CLASS_32        1
#define ELF_DATA_LSB        1
#define ELF_VERSION_CURRENT 1

#define ELF_TYPE_EXEC       2
#define ELF_MACHINE_386     3

#define ELF_PT_LOAD         1
#define ELF_PF_W            2

struct __attribute__((packed)) Elf32Header {
    unsigned char ident[16];
    unsigned short type;
    unsigned short machine;
    unsigned version;
    unsigned entry;
    unsigned phoff;
    unsigned shoff;
    unsigned flags;
    unsigned short ehsize;
    unsigned short phentsize;
    unsigned short phnum;
    unsigned short shentsize;
    unsigned short shnum;
    unsigned short shstrndx;
};

struct __attribute__((packed)) Elf32ProgramHeader {
    unsigned type;
    unsigned offset;
    unsigned vaddr;
    unsigned paddr;
    unsigned filesz;
    unsigned memsz;
    unsigned flags;
    unsigned align;
};

static int read_exact(
    const char *path,
    unsigned offset,
    void *buffer,
    unsigned size
) {
    int result = vfs_read_at(
        path,
        offset,
        (char *)buffer,
        size
    );

    if (result != (int)size) {
        kprintf(
            "ELF: read failed offset=%u requested=%u got=%d\n",
            offset,
            size,
            result
        );
        return 0;
    }

    return 1;
}

static int add_page(
    address_space *space,
    elf32_image *image,
    unsigned virtual_address,
    unsigned flags
) {
    for (unsigned i = 0; i < image->page_count; ++i) {
        if (image->pages[i].virtual_address == virtual_address)
            return 1;
    }

    if (image->page_count >= ELF32_MAX_PAGES) {
        kprintf("ELF: maximum page count exceeded\n");
        return 0;
    }

    unsigned physical = pmm_alloc();

    if (!physical) {
        kprintf("ELF: physical allocation failed\n");
        return 0;
    }

    unsigned char *memory = (unsigned char *)physical;

    for (unsigned i = 0; i < ELF_PAGE_SIZE; ++i)
        memory[i] = 0;

    if (!address_space_map_user(
            space,
            virtual_address,
            physical,
            2u
        )) {
        kprintf("ELF: mapping failed at %x\n", virtual_address);
        pmm_free(physical);
        return 0;
    }

    elf32_page *page = &image->pages[image->page_count++];

    page->virtual_address = virtual_address;
    page->physical_address = physical;

    (void)flags;

    return 1;
}

static int copy_to_image(
    address_space *space,
    elf32_image *image,
    unsigned destination,
    const char *source,
    unsigned size
) {
    unsigned copied = 0;

    while (copied < size) {
        unsigned virtual_address = destination + copied;

        unsigned offset =
            virtual_address & (ELF_PAGE_SIZE - 1);

        unsigned amount = ELF_PAGE_SIZE - offset;

        if (amount > size - copied)
            amount = size - copied;

        unsigned physical = address_space_translate_user(
            space,
            virtual_address
        );

        if (!physical) {
            kprintf(
                "ELF: translation failed at %x\n",
                virtual_address
            );
            return 0;
        }

        unsigned char *target = (unsigned char *)physical;

        for (unsigned i = 0; i < amount; ++i)
            target[i] = (unsigned char)source[copied + i];

        copied += amount;
    }

    (void)image;
    return 1;
}

static int load_segment(
    const char *path,
    address_space *space,
    elf32_image *image,
    const Elf32ProgramHeader *segment,
    unsigned file_size
) {
    if (segment->memsz == 0)
        return segment->filesz == 0;

    if (segment->filesz > segment->memsz) {
        kprintf("ELF: filesz exceeds memsz\n");
        return 0;
    }

    if (segment->offset > file_size ||
        segment->filesz > file_size - segment->offset) {
        kprintf("ELF: segment extends beyond file\n");
        return 0;
    }

    if (segment->vaddr < ELF_USER_MIN ||
        segment->vaddr >= ELF_USER_MAX) {
        kprintf("ELF: invalid segment address %x\n", segment->vaddr);
        return 0;
    }

    if (segment->memsz > ELF_USER_MAX - segment->vaddr) {
        kprintf("ELF: segment too large\n");
        return 0;
    }

    unsigned end = segment->vaddr + segment->memsz;

    if (end <= segment->vaddr || end > ELF_USER_MAX) {
        kprintf("ELF: invalid segment end\n");
        return 0;
    }

    unsigned first_page =
        segment->vaddr & ~(ELF_PAGE_SIZE - 1);

    unsigned last_page =
        (end - 1) & ~(ELF_PAGE_SIZE - 1);

    unsigned map_flags = segment->flags & ELF_PF_W;

    for (unsigned page = first_page;; page += ELF_PAGE_SIZE) {
        if (!add_page(space, image, page, map_flags))
            return 0;

        if (page == last_page)
            break;

        if (page > 0xFFFFFFFFu - ELF_PAGE_SIZE)
            return 0;
    }

    if (segment->filesz == 0)
        return 1;

    char buffer[256];

    unsigned remaining = segment->filesz;
    unsigned file_offset = segment->offset;
    unsigned destination = segment->vaddr;

    while (remaining) {
        unsigned amount = remaining;

        if (amount > sizeof(buffer))
            amount = sizeof(buffer);

        if (!read_exact(path, file_offset, buffer, amount))
            return 0;

        if (!copy_to_image(
                space,
                image,
                destination,
                buffer,
                amount
            ))
            return 0;

        file_offset += amount;
        destination += amount;
        remaining -= amount;
    }

    return 1;
}

extern "C" int elf32_load(
    const char *path,
    address_space *space,
    elf32_image *image
) {
    kprintf("ELF: loading %s\n", path ? path : "(null)");

    if (!path || !space || !space->directory || !image) {
        kprintf("ELF: invalid arguments\n");
        return 0;
    }

    image->entry = 0;
    image->page_count = 0;

    unsigned file_type = 0;
    unsigned file_size = 0;

    int stat_result = vfs_stat(path, &file_type, &file_size);

    if (!stat_result) {
        kprintf("ELF: vfs_stat failed for %s\n", path);
        return 0;
    }

    kprintf(
        "ELF: file type=%u size=%u\n",
        file_type,
        file_size
    );

    if (file_type != VFS_FILE) {
        kprintf("ELF: path is not a regular file\n");
        return 0;
    }

    if (file_size < sizeof(Elf32Header)) {
        kprintf("ELF: file too small\n");
        return 0;
    }

    Elf32Header header;

    if (!read_exact(path, 0, &header, sizeof(header))) {
        kprintf("ELF: could not read ELF header\n");
        return 0;
    }

    if (header.ident[0] != 0x7F ||
        header.ident[1] != 'E' ||
        header.ident[2] != 'L' ||
        header.ident[3] != 'F') {
        kprintf("ELF: invalid magic\n");
        return 0;
    }

    if (header.ident[4] != ELF_CLASS_32) {
        kprintf("ELF: not a 32-bit executable\n");
        return 0;
    }

    if (header.ident[5] != ELF_DATA_LSB) {
        kprintf("ELF: unsupported byte order\n");
        return 0;
    }

    if (header.ident[6] != ELF_VERSION_CURRENT) {
        kprintf("ELF: unsupported ELF version\n");
        return 0;
    }

    if (header.type != ELF_TYPE_EXEC) {
        kprintf("ELF: not an executable (type=%u)\n", header.type);
        return 0;
    }

    if (header.machine != ELF_MACHINE_386) {
        kprintf("ELF: wrong architecture (machine=%u)\n", header.machine);
        return 0;
    }

    if (header.version != ELF_VERSION_CURRENT) {
        kprintf("ELF: invalid header version\n");
        return 0;
    }

    if (header.ehsize != sizeof(Elf32Header) ||
        header.phentsize != sizeof(Elf32ProgramHeader) ||
        header.phnum == 0 ||
        header.phnum > 32) {
        kprintf("ELF: invalid program header table\n");
        return 0;
    }

    if (header.phoff > file_size ||
        header.phnum >
            (file_size - header.phoff) / sizeof(Elf32ProgramHeader)) {
        kprintf("ELF: program header table outside file\n");
        return 0;
    }

    kprintf(
        "ELF: entry=%x phoff=%u phnum=%u\n",
        header.entry,
        header.phoff,
        header.phnum
    );

    int entry_is_loaded = 0;

    for (unsigned i = 0; i < header.phnum; ++i) {
        Elf32ProgramHeader segment;

        unsigned offset =
            header.phoff + i * sizeof(Elf32ProgramHeader);

        if (!read_exact(
                path,
                offset,
                &segment,
                sizeof(segment)
            )) {
            kprintf("ELF: failed reading program header %u\n", i);
            goto failure;
        }

        if (segment.type != ELF_PT_LOAD)
            continue;

        kprintf(
            "ELF: segment %u vaddr=%x offset=%x filesz=%u memsz=%u flags=%x\n",
            i,
            segment.vaddr,
            segment.offset,
            segment.filesz,
            segment.memsz,
            segment.flags
        );

        if (!load_segment(
                path,
                space,
                image,
                &segment,
                file_size
            )) {
            kprintf("ELF: failed loading segment %u\n", i);
            goto failure;
        }

        unsigned segment_end = segment.vaddr + segment.memsz;

        if (header.entry >= segment.vaddr &&
            header.entry < segment_end)
            entry_is_loaded = 1;
    }

    if (!entry_is_loaded) {
        kprintf("ELF: entry point %x is not in a loaded segment\n",
                header.entry);
        goto failure;
    }

    image->entry = header.entry;

    kprintf(
        "ELF: loaded successfully, entry=%x pages=%u\n",
        image->entry,
        image->page_count
    );

    return 1;

failure:
    kprintf("ELF: unloading failed image\n");
    elf32_unload(space, image);
    return 0;
}

extern "C" void elf32_unload(
    address_space *space,
    elf32_image *image
) {
    if (!space || !image)
        return;

    for (unsigned i = 0; i < image->page_count; ++i) {
        address_space_unmap_user(
            space,
            image->pages[i].virtual_address
        );

        pmm_free(image->pages[i].physical_address);

        image->pages[i].virtual_address = 0;
        image->pages[i].physical_address = 0;
    }

    image->page_count = 0;
    image->entry = 0;
}
