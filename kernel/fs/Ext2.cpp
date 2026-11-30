#include "fs/ext2.h"
#include "storage/block_device.h"

#define EXT2_MAGIC              0xEF53
#define EXT2_ROOT_INODE         2
#define EXT2_SUPER_OFFSET       1024
#define EXT2_INODE_SIZE_MIN     128
#define EXT2_GROUP_DESC_SIZE    32

#define EXT2_FEATURE_COMPAT_HAS_JOURNAL 0x0004
#define EXT2_FEATURE_INCOMPAT_FILETYPE  0x0002

#define EXT2_FEATURE_RO_COMPAT_SUPPORTED 0x0007

#define EXT2_S_IFMT   0xF000
#define EXT2_S_IFREG  0x8000
#define EXT2_S_IFDIR  0x4000

#define EXT2_NDIR_BLOCKS 12

struct Ext2Inode {
    unsigned mode;
    unsigned size;
    unsigned blocks[15];
};

struct Ext2State {
    block_device device;

    unsigned mounted;
    unsigned block_size;
    unsigned sectors_per_block;

    unsigned total_blocks;
    unsigned total_inodes;

    unsigned first_data_block;
    unsigned blocks_per_group;
    unsigned inodes_per_group;

    unsigned inode_size;
    unsigned group_count;

    unsigned feature_compat;
    unsigned feature_incompat;
    unsigned feature_ro_compat;
};

static Ext2State ext2;

static unsigned char super_buffer[1024];
static unsigned char io_buffer[4096];
static unsigned char inode_buffer[4096];
static unsigned char group_buffer[4096];
static unsigned char data_buffer[4096];

static unsigned char indirect_buffers[3][4096];

static unsigned ext_read16(const unsigned char *p) {
    return (unsigned)p[0] |
           ((unsigned)p[1] << 8);
}

static unsigned ext_read32(const unsigned char *p) {
    return (unsigned)p[0] |
           ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) |
           ((unsigned)p[3] << 24);
}

static void ext_copy(
    void *destination,
    const void *source,
    unsigned size
) {
    unsigned char *d = (unsigned char *)destination;
    const unsigned char *s = (const unsigned char *)source;

    for (unsigned i = 0; i < size; ++i)
        d[i] = s[i];
}

static int ext_equal(
    const char *a,
    const char *b,
    unsigned length
) {
    for (unsigned i = 0; i < length; ++i) {
        if (a[i] != b[i])
            return 0;
    }

    return 1;
}

static int ext_read_block(
    unsigned block,
    void *buffer
) {
    if (!ext2.mounted || !buffer)
        return 0;

    if (block >= ext2.total_blocks)
        return 0;

    if (block > 0xFFFFFFFFu / ext2.sectors_per_block)
        return 0;

    unsigned lba = block * ext2.sectors_per_block;

    if (lba >= ext2.device.sector_count ||
        ext2.sectors_per_block >
            ext2.device.sector_count - lba)
        return 0;

    return ext2.device.read(
        ext2.device.id,
        lba,
        ext2.sectors_per_block,
        buffer
    );
}

static int ext_read_inode(
    unsigned inode_number,
    Ext2Inode *out
) {
    if (!out || inode_number == 0 ||
        inode_number > ext2.total_inodes)
        return 0;

    unsigned zero_based = inode_number - 1;

    unsigned group =
        zero_based / ext2.inodes_per_group;

    unsigned index =
        zero_based % ext2.inodes_per_group;

    if (group >= ext2.group_count)
        return 0;

    unsigned descriptor_offset =
        group * EXT2_GROUP_DESC_SIZE;

    unsigned descriptor_block =
        (ext2.block_size == 1024) ? 2 : 1;

    descriptor_block +=
        descriptor_offset / ext2.block_size;

    unsigned descriptor_inside =
        descriptor_offset % ext2.block_size;

    if (!ext_read_block(descriptor_block, group_buffer))
        return 0;

    unsigned inode_table =
        ext_read32(group_buffer + descriptor_inside + 8);

    if (!inode_table || inode_table >= ext2.total_blocks)
        return 0;

    unsigned inode_offset =
        index * ext2.inode_size;

    unsigned block_offset =
        inode_offset % ext2.block_size;

    unsigned inode_block =
        inode_table + inode_offset / ext2.block_size;

    if (block_offset + EXT2_INODE_SIZE_MIN > ext2.block_size)
        return 0;

    if (!ext_read_block(inode_block, inode_buffer))
        return 0;

    const unsigned char *raw =
        inode_buffer + block_offset;

    out->mode = ext_read16(raw);
    out->size = ext_read32(raw + 4);

    /*
     * The high size word is stored in i_dir_acl for regular
     * files when LARGE_FILE is enabled. This implementation
     * deliberately rejects files larger than 4 GiB.
     */
    if ((out->mode & EXT2_S_IFMT) == EXT2_S_IFREG) {
        if (ext_read32(raw + 108) != 0)
            return 0;
    }

    for (unsigned i = 0; i < 15; ++i)
        out->blocks[i] = ext_read32(raw + 40 + i * 4);

    return 1;
}

static int ext_indirect_get(
    unsigned block,
    unsigned index,
    unsigned *result
) {
    if (!result)
        return 0;

    if (!block) {
        *result = 0;
        return 1;
    }

    if (block >= ext2.total_blocks)
        return 0;

    if (index >= ext2.block_size / 4)
        return 0;

    if (!ext_read_block(block, indirect_buffers[0]))
        return 0;

    unsigned value =
        ext_read32(indirect_buffers[0] + index * 4);

    if (value >= ext2.total_blocks && value != 0)
        return 0;

    *result = value;
    return 1;
}

static int ext_map_block(
    const Ext2Inode *inode,
    unsigned logical,
    unsigned *physical
) {
    if (!inode || !physical)
        return 0;

    if (logical < EXT2_NDIR_BLOCKS) {
        *physical = inode->blocks[logical];

        return *physical == 0 ||
               *physical < ext2.total_blocks;
    }

    unsigned entries = ext2.block_size / 4;

    logical -= EXT2_NDIR_BLOCKS;

    /* Single indirect. */
    if (logical < entries) {
        return ext_indirect_get(
            inode->blocks[12],
            logical,
            physical
        );
    }

    logical -= entries;

    /* Double indirect. */
    unsigned square = entries * entries;

    if (logical < square) {
        unsigned first = logical / entries;
        unsigned second = logical % entries;
        unsigned middle;

        if (!ext_indirect_get(
                inode->blocks[13],
                first,
                &middle))
            return 0;

        return ext_indirect_get(
            middle,
            second,
            physical
        );
    }

    logical -= square;

    /* Triple indirect. */
    unsigned cube = square * entries;

    if (logical >= cube)
        return 0;

    unsigned first = logical / square;
    unsigned remainder = logical % square;

    unsigned second = remainder / entries;
    unsigned third = remainder % entries;

    unsigned middle;
    unsigned inner;

    if (!ext_indirect_get(
            inode->blocks[14],
            first,
            &middle))
        return 0;

    if (!ext_indirect_get(
            middle,
            second,
            &inner))
        return 0;

    return ext_indirect_get(
        inner,
        third,
        physical
    );
}

static int ext_read_inode_at(
    const Ext2Inode *inode,
    unsigned offset,
    char *buffer,
    unsigned size
) {
    if (!inode || (!buffer && size))
        return -1;

    if (offset >= inode->size || !size)
        return 0;

    if (size > inode->size - offset)
        size = inode->size - offset;

    unsigned completed = 0;

    while (completed < size) {
        unsigned absolute = offset + completed;

        unsigned logical =
            absolute / ext2.block_size;

        unsigned inside =
            absolute % ext2.block_size;

        unsigned amount =
            ext2.block_size - inside;

        if (amount > size - completed)
            amount = size - completed;

        unsigned physical;

        if (!ext_map_block(inode, logical, &physical))
            return -1;

        if (!physical) {
            for (unsigned i = 0; i < amount; ++i)
                buffer[completed + i] = 0;
        } else {
            if (!ext_read_block(physical, data_buffer))
                return -1;

            ext_copy(
                buffer + completed,
                data_buffer + inside,
                amount
            );
        }

        completed += amount;
    }

    return (int)completed;
}

static int ext_lookup_child(
    const Ext2Inode *directory,
    const char *name,
    unsigned name_length,
    unsigned *result
) {
    if (!directory || !name || !result)
        return 0;

    if ((directory->mode & EXT2_S_IFMT) != EXT2_S_IFDIR)
        return 0;

    unsigned offset = 0;

    while (offset < directory->size) {
        unsigned logical =
            offset / ext2.block_size;

        unsigned physical;

        if (!ext_map_block(directory, logical, &physical))
            return 0;

        if (!physical)
            return 0;

        if (!ext_read_block(physical, data_buffer))
            return 0;

        unsigned position = 0;

        while (position < ext2.block_size &&
               offset + position < directory->size) {
            const unsigned char *entry =
                data_buffer + position;

            unsigned inode = ext_read32(entry);
            unsigned record_length = ext_read16(entry + 4);

            unsigned entry_name_length;

            if (ext2.feature_incompat &
                EXT2_FEATURE_INCOMPAT_FILETYPE) {
                entry_name_length = entry[6];
            } else {
                entry_name_length = ext_read16(entry + 6);
            }

            if (record_length < 8 ||
                (record_length & 3) != 0 ||
                record_length > ext2.block_size - position ||
                entry_name_length > record_length - 8)
                return 0;

            if (inode &&
                entry_name_length == name_length &&
                ext_equal(
                    (const char *)(entry + 8),
                    name,
                    name_length
                )) {
                *result = inode;
                return 1;
            }

            position += record_length;
        }

        unsigned advance =
            ext2.block_size -
            (offset % ext2.block_size);

        if (advance > directory->size - offset)
            advance = directory->size - offset;

        offset += advance;
    }

    return 0;
}

static int ext_resolve(
    const char *path,
    Ext2Inode *out
) {
    if (!path || !out || path[0] != '/')
        return 0;

    Ext2Inode current;

    if (!ext_read_inode(EXT2_ROOT_INODE, &current))
        return 0;

    unsigned position = 1;

    while (path[position]) {
        if ((current.mode & EXT2_S_IFMT) != EXT2_S_IFDIR)
            return 0;

        char component[256];
        unsigned length = 0;

        while (path[position] && path[position] != '/') {
            if (length >= 255)
                return 0;

            component[length++] = path[position++];
        }

        if (!length)
            return 0;

        if (path[position] == '/') {
            ++position;

            if (!path[position])
                return 0;
        }

        unsigned child;

        if (!ext_lookup_child(
                &current,
                component,
                length,
                &child))
            return 0;

        if (!ext_read_inode(child, &current))
            return 0;
    }

    *out = current;
    return 1;
}

extern "C" int ext2_mount(unsigned device_index) {
    ext2.mounted = 0;

    if (!block_device_get(device_index, &ext2.device))
        return 0;

    if (ext2.device.sector_count < 4)
        return 0;

    if (!ext2.device.read(
            ext2.device.id,
            2,
            2,
            super_buffer))
        return 0;

    if (ext_read16(super_buffer + 56) != EXT2_MAGIC)
        return 0;

    unsigned revision =
        ext_read32(super_buffer + 76);

    if (revision > 1)
        return 0;

    ext2.total_inodes =
        ext_read32(super_buffer);

    ext2.total_blocks =
        ext_read32(super_buffer + 4);

    ext2.first_data_block =
        ext_read32(super_buffer + 20);

    unsigned log_block_size =
        ext_read32(super_buffer + 24);

    if (log_block_size > 2)
        return 0;

    ext2.block_size = 1024u << log_block_size;
    ext2.sectors_per_block = ext2.block_size / 512;

    ext2.blocks_per_group =
        ext_read32(super_buffer + 32);

    ext2.inodes_per_group =
        ext_read32(super_buffer + 40);

    ext2.feature_compat =
        ext_read32(super_buffer + 92);

    ext2.feature_incompat =
        ext_read32(super_buffer + 96);

    ext2.feature_ro_compat =
        ext_read32(super_buffer + 100);

    if (!ext2.total_inodes ||
        !ext2.total_blocks ||
        !ext2.blocks_per_group ||
        !ext2.inodes_per_group)
        return 0;

    if (ext2.blocks_per_group > ext2.block_size * 8 ||
        ext2.inodes_per_group > ext2.block_size * 8)
        return 0;

    if (ext2.total_blocks >
        ext2.device.sector_count / ext2.sectors_per_block)
        return 0;

    if (ext2.first_data_block !=
        (ext2.block_size == 1024 ? 1u : 0u))
        return 0;

    /*
     * Journaling requires recovery support. Unknown incompatible
     * and read-only-compatible features are rejected.
     */
    if (ext2.feature_compat &
        EXT2_FEATURE_COMPAT_HAS_JOURNAL)
        return 0;

    if (ext2.feature_incompat &
        ~EXT2_FEATURE_INCOMPAT_FILETYPE)
        return 0;

    if (ext2.feature_ro_compat &
        ~EXT2_FEATURE_RO_COMPAT_SUPPORTED)
        return 0;

    if (revision == 0) {
        ext2.inode_size = 128;
    } else {
        ext2.inode_size =
            ext_read16(super_buffer + 88);
    }

    if (ext2.inode_size < EXT2_INODE_SIZE_MIN ||
        ext2.inode_size > ext2.block_size ||
        (ext2.block_size % ext2.inode_size) != 0)
        return 0;

    unsigned block_groups =
        (ext2.total_blocks - ext2.first_data_block +
         ext2.blocks_per_group - 1) /
        ext2.blocks_per_group;

    unsigned inode_groups =
        (ext2.total_inodes + ext2.inodes_per_group - 1) /
        ext2.inodes_per_group;

    ext2.group_count =
        block_groups > inode_groups
            ? block_groups
            : inode_groups;

    if (!ext2.group_count)
        return 0;

    ext2.mounted = 1;

    Ext2Inode root;

    if (!ext_read_inode(EXT2_ROOT_INODE, &root) ||
        (root.mode & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        ext2.mounted = 0;
        return 0;
    }

    return 1;
}

extern "C" int ext2_is_mounted(void) {
    return ext2.mounted ? 1 : 0;
}

extern "C" int ext2_stat(
    const char *path,
    unsigned *type,
    unsigned *size
) {
    if (!ext2.mounted || !type || !size)
        return 0;

    Ext2Inode inode;

    if (!ext_resolve(path, &inode))
        return 0;

    unsigned mode = inode.mode & EXT2_S_IFMT;

    if (mode == EXT2_S_IFDIR)
        *type = VFS_DIRECTORY;
    else if (mode == EXT2_S_IFREG)
        *type = VFS_FILE;
    else
        return 0;

    *size = inode.size;
    return 1;
}

extern "C" int ext2_read_at(
    const char *path,
    unsigned offset,
    char *buffer,
    unsigned size
) {
    if (!ext2.mounted || (!buffer && size))
        return -1;

    Ext2Inode inode;

    if (!ext_resolve(path, &inode))
        return -1;

    if ((inode.mode & EXT2_S_IFMT) != EXT2_S_IFREG)
        return -1;

    return ext_read_inode_at(
        &inode,
        offset,
        buffer,
        size
    );
}

extern "C" int ext2_read(
    const char *path,
    char *buffer,
    unsigned capacity
) {
    if (!ext2.mounted || !buffer)
        return -1;

    Ext2Inode inode;

    if (!ext_resolve(path, &inode))
        return -1;

    if ((inode.mode & EXT2_S_IFMT) != EXT2_S_IFREG)
        return -1;

    unsigned amount = inode.size;

    if (amount > capacity)
        amount = capacity;

    return ext_read_inode_at(
        &inode,
        0,
        buffer,
        amount
    );
}

extern "C" int ext2_list(
    const char *path,
    struct vfs_dirent *entries,
    unsigned capacity
) {
    if (!ext2.mounted || (!entries && capacity))
        return -1;

    Ext2Inode directory;

    if (!ext_resolve(path, &directory))
        return -1;

    if ((directory.mode & EXT2_S_IFMT) != EXT2_S_IFDIR)
        return -1;

    unsigned total = 0;
    unsigned offset = 0;

    while (offset < directory.size) {
        unsigned logical =
            offset / ext2.block_size;

        unsigned physical;

        if (!ext_map_block(&directory, logical, &physical))
            return -1;

        if (!physical)
            return -1;

        if (!ext_read_block(physical, data_buffer))
            return -1;

        unsigned position = 0;

        while (position < ext2.block_size &&
               offset + position < directory.size) {
            const unsigned char *entry =
                data_buffer + position;

            unsigned inode_number = ext_read32(entry);
            unsigned record_length = ext_read16(entry + 4);

            unsigned name_length;

            if (ext2.feature_incompat &
                EXT2_FEATURE_INCOMPAT_FILETYPE) {
                name_length = entry[6];
            } else {
                name_length = ext_read16(entry + 6);
            }

            if (record_length < 8 ||
                (record_length & 3) != 0 ||
                record_length > ext2.block_size - position ||
                name_length > record_length - 8)
                return -1;

            if (inode_number) {
                const char *name =
                    (const char *)(entry + 8);

                if (!(name_length == 1 && name[0] == '.') &&
                    !(name_length == 2 &&
                      name[0] == '.' && name[1] == '.')) {

                    if (total < capacity &&
                        name_length < VFS_NAME_MAX) {
                        struct vfs_dirent *out =
                            &entries[total];

                        for (unsigned i = 0; i < name_length; ++i)
                            out->name[i] = name[i];

                        out->name[name_length] = '\0';

                        Ext2Inode child;

                        if (!ext_read_inode(inode_number, &child))
                            return -1;

                        unsigned mode =
                            child.mode & EXT2_S_IFMT;

                        if (mode == EXT2_S_IFDIR)
                            out->type = VFS_DIRECTORY;
                        else if (mode == EXT2_S_IFREG)
                            out->type = VFS_FILE;
                        else
                            out->type = 0;

                        out->size = child.size;
                    }

                    ++total;
                }
            }

            position += record_length;
        }

        unsigned advance =
            ext2.block_size -
            (offset % ext2.block_size);

        if (advance > directory.size - offset)
            advance = directory.size - offset;

        offset += advance;
    }

    return (int)total;
}

/* Ext2 is read-only for this implementation. */

static int ext_readonly_create(void *, const char *) {
    return 0;
}

static int ext_readonly_mkdir(void *, const char *) {
    return 0;
}

static int ext_readonly_remove(void *, const char *) {
    return 0;
}

static int ext_readonly_write(
    void *,
    const char *,
    const char *,
    unsigned
) {
    return 0;
}

static int ext_readonly_write_at(
    void *,
    const char *,
    unsigned,
    const char *,
    unsigned
) {
    return 0;
}

static int ext_readonly_truncate(
    void *,
    const char *,
    unsigned
) {
    return 0;
}

static int ext_readonly_rename(
    void *,
    const char *,
    const char *
) {
    return 0;
}

static int ext_driver_read(
    void *,
    const char *path,
    char *buffer,
    unsigned capacity
) {
    return ext2_read(path, buffer, capacity);
}

static int ext_driver_read_at(
    void *,
    const char *path,
    unsigned offset,
    char *buffer,
    unsigned size
) {
    return ext2_read_at(path, offset, buffer, size);
}

static int ext_driver_list(
    void *,
    const char *path,
    struct vfs_dirent *entries,
    unsigned capacity
) {
    return ext2_list(path, entries, capacity);
}

static int ext_driver_stat(
    void *,
    const char *path,
    unsigned *type,
    unsigned *size
) {
    return ext2_stat(path, type, size);
}

static const struct vfs_fs_ops ext2_operations = {
    ext_readonly_create,
    ext_readonly_mkdir,
    ext_readonly_remove,
    ext_readonly_write,
    ext_driver_read,
    ext_driver_list,
    ext_driver_stat,
    ext_driver_read_at,
    ext_readonly_write_at,
    ext_readonly_truncate,
    ext_readonly_rename
};

extern "C" const struct vfs_fs_ops *ext2_get_operations(void) {
    return &ext2_operations;
}
