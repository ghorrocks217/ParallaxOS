#include "fs/iso9660.h"
#include "storage/block_device.h"

#define ISO_SECTOR_SIZE  2048
#define DEVICE_SECTOR   512
#define ISO_SECTORS_PER_BLOCK 4

#define ISO_MAX_VOLUME_BLOCKS 0x7FFFFFFFu
#define ISO_FLAG_DIRECTORY    0x02

extern "C" void kprintf(const char *format, ...);

struct IsoRecord {
    unsigned extent;
    unsigned size;
    unsigned flags;
    unsigned name_length;
    unsigned char name[256];
};

struct IsoState {
    int mounted;
    block_device device;
    unsigned volume_blocks;
    IsoRecord root;
};

static IsoState iso;

extern "C" void kprintf(const char *format, ...);

static unsigned iso_min(unsigned a, unsigned b) {
    return a < b ? a : b;
}

static unsigned iso_strlen(const char *s) {
    unsigned n = 0;

    if (!s)
        return 0;

    while (s[n])
        ++n;

    return n;
}

static int iso_equal_ci(char a, char b) {
    if (a >= 'a' && a <= 'z')
        a -= 32;

    if (b >= 'a' && b <= 'z')
        b -= 32;

    return a == b;
}

static unsigned iso_read_le16(const unsigned char *p) {
    return (unsigned)p[0] |
           ((unsigned)p[1] << 8);
}

static unsigned iso_read_be16(const unsigned char *p) {
    return ((unsigned)p[0] << 8) |
           (unsigned)p[1];
}

static unsigned iso_read_le32(const unsigned char *p) {
    return iso_read_le16(p) |
           (iso_read_le16(p + 2) << 16);
}

static unsigned iso_read_be32(const unsigned char *p) {
    return ((unsigned)p[0] << 24) |
           ((unsigned)p[1] << 16) |
           ((unsigned)p[2] << 8) |
           (unsigned)p[3];
}

/*
 * ISO9660 stores important numeric fields twice:
 * once little-endian and once big-endian.
 * Reject inconsistent values.
 */
static int iso_read_both32(
    const unsigned char *p,
    unsigned *value
) {
    if (!p || !value)
        return 0;

    unsigned le = iso_read_le32(p);
    unsigned be = iso_read_be32(p + 4);

    if (le != be)
        return 0;

    *value = le;
    return 1;
}

static int iso_read_both16(
    const unsigned char *p,
    unsigned *value
) {
    if (!p || !value)
        return 0;

    unsigned le = iso_read_le16(p);
    unsigned be = iso_read_be16(p + 2);

    if (le != be)
        return 0;

    *value = le;
    return 1;
}

static int iso_read_block(
    unsigned block,
    unsigned char *buffer
) {
    if (!iso.mounted || !buffer)
        return 0;

    if (block >= iso.volume_blocks)
        return 0;

    if (block > 0x3FFFFFFFu)
        return 0;

    unsigned lba = block * ISO_SECTORS_PER_BLOCK;

    if (lba > iso.device.sector_count ||
        ISO_SECTORS_PER_BLOCK >
            iso.device.sector_count - lba)
        return 0;

    return iso.device.read(
        iso.device.id,
        lba,
        ISO_SECTORS_PER_BLOCK,
        buffer
    );
}

static int iso_valid_extent(
    unsigned extent,
    unsigned size
) {
    if (extent >= iso.volume_blocks)
        return 0;

    if (size == 0)
        return 1;

    unsigned blocks =
        size / ISO_SECTOR_SIZE;

    if (size % ISO_SECTOR_SIZE)
        ++blocks;

    if (blocks > iso.volume_blocks - extent)
        return 0;

    return 1;
}

static int iso_parse_record(
    const unsigned char *data,
    unsigned available,
    IsoRecord *record
) {
    if (!data || !record || available < 34)
        return 0;

    unsigned length = data[0];

    if (length < 34 || length > available)
        return 0;

    unsigned name_length = data[32];

    if (name_length == 0 ||
        name_length > 255 ||
        33 + name_length > length)
        return 0;

    unsigned extent;
    unsigned size;

    if (!iso_read_both32(data + 2, &extent))
        return 0;

    if (!iso_read_both32(data + 10, &size))
        return 0;

    unsigned flags = data[25];

    if (!iso_valid_extent(extent, size))
        return 0;

    record->extent = extent;
    record->size = size;
    record->flags = flags;
    record->name_length = name_length;

    for (unsigned i = 0; i < name_length; ++i)
        record->name[i] = data[33 + i];

    return 1;
}

static int iso_name_matches(
    const IsoRecord *record,
    const char *wanted
) {
    if (!record || !wanted)
        return 0;

    unsigned wanted_length = iso_strlen(wanted);

    if (!wanted_length)
        return 0;

    unsigned stored_length = record->name_length;

    /*
     * ISO special entries:
     * 0 = current directory
     * 1 = parent directory
     */
    if (stored_length == 1 &&
        (record->name[0] == 0 ||
         record->name[0] == 1))
        return 0;

    /*
     * Ignore the ;version suffix.
     */
    unsigned visible_length = 0;

    while (visible_length < stored_length &&
           record->name[visible_length] != ';')
        ++visible_length;

    /*
     * Ignore a trailing dot.
     */
    if (visible_length &&
        record->name[visible_length - 1] == '.')
        --visible_length;

    if (visible_length != wanted_length)
        return 0;

    for (unsigned i = 0; i < visible_length; ++i) {
        if (!iso_equal_ci(
                (char)record->name[i],
                wanted[i]))
            return 0;
    }

    return 1;
}

/*
 * Search one directory for a named entry.
 */
static int iso_find_entry(
    const IsoRecord *directory,
    const char *name,
    IsoRecord *result
) {
    if (!directory || !name || !result)
        return 0;

    if (!(directory->flags & ISO_FLAG_DIRECTORY))
        return 0;

    unsigned blocks =
        directory->size / ISO_SECTOR_SIZE;

    if (directory->size % ISO_SECTOR_SIZE)
        ++blocks;

    unsigned char buffer[ISO_SECTOR_SIZE];

    for (unsigned block = 0; block < blocks; ++block) {
        unsigned current_block =
            directory->extent + block;

        if (!iso_read_block(current_block, buffer))
            return 0;

        unsigned remaining =
            directory->size - block * ISO_SECTOR_SIZE;

        unsigned limit =
            iso_min(remaining, ISO_SECTOR_SIZE);

        unsigned offset = 0;

        while (offset < limit) {
            unsigned record_length = buffer[offset];

            /*
             * Zero means the rest of this logical
             * block contains no more directory entries.
             */
            if (record_length == 0)
                break;

            if (record_length > limit - offset)
                return 0;

            IsoRecord candidate;

            if (!iso_parse_record(
                    buffer + offset,
                    limit - offset,
                    &candidate))
                return 0;

            if (iso_name_matches(&candidate, name)) {
                *result = candidate;
                return 1;
            }

            offset += record_length;
        }
    }

    return 0;
}

/*
 * Resolve an absolute VFS-relative path.
 *
 * Example:
 *   /README.TXT
 *   /DOCS/MANUAL.TXT
 */
static int iso_resolve(
    const char *path,
    IsoRecord *result
) {
    if (!iso.mounted || !path || !result)
        return 0;

    if (path[0] != '/')
        return 0;

    unsigned length = iso_strlen(path);

    if (length >= VFS_PATH_MAX)
        return 0;

    IsoRecord current = iso.root;

    if (length == 1) {
        *result = current;
        return 1;
    }

    unsigned position = 1;

    while (position < length) {
        unsigned start = position;

        while (position < length &&
               path[position] != '/')
            ++position;

        unsigned component_length =
            position - start;

        if (!component_length)
            return 0;

        if (component_length >= VFS_NAME_MAX)
            return 0;

        char component[VFS_NAME_MAX];

        for (unsigned i = 0; i < component_length; ++i) {
            char c = path[start + i];

            if ((unsigned char)c < 32)
                return 0;

            component[i] = c;
        }

        component[component_length] = '\0';

        if (!(current.flags & ISO_FLAG_DIRECTORY))
            return 0;

        IsoRecord next;

        if (!iso_find_entry(
                &current,
                component,
                &next))
            return 0;

        current = next;

        if (position < length) {
            ++position;

            if (position == length)
                return 0;
        }
    }

    *result = current;
    return 1;
}


int iso9660_mount(unsigned device_index) {
    iso.mounted = 0;

    kprintf("ISO: attempting device %u\n", device_index);

    if (!block_device_get(device_index, &iso.device)) {
        kprintf("ISO ERROR: block_device_get failed\n");
        return 0;
    }

    kprintf(
        "ISO: device=%u sectors=%u\n",
        iso.device.id,
        iso.device.sector_count
    );

    if (!iso.device.read) {
        kprintf("ISO ERROR: no read function\n");
        return 0;
    }

    unsigned device_blocks =
        iso.device.sector_count / ISO_SECTORS_PER_BLOCK;

    if (device_blocks <= 16) {
        kprintf("ISO ERROR: device too small\n");
        return 0;
    }

    unsigned char buffer[ISO_SECTOR_SIZE];

    int found_primary = 0;
    unsigned volume_blocks = 0;
    IsoRecord root;

    /*
     * Scan available volume descriptors.
     * ISO9660 descriptors begin at logical block 16.
     */
    for (unsigned block = 16;
         block < 80 && block < device_blocks;
         ++block) {

        unsigned lba = block * ISO_SECTORS_PER_BLOCK;

        if (lba > iso.device.sector_count ||
            ISO_SECTORS_PER_BLOCK >
                iso.device.sector_count - lba) {
            kprintf("ISO ERROR: descriptor outside device\n");
            return 0;
        }

        if (!iso.device.read(
                iso.device.id,
                lba,
                ISO_SECTORS_PER_BLOCK,
                buffer)) {
            kprintf(
                "ISO ERROR: failed reading descriptor block %u (LBA %u)\n",
                block,
                lba
            );
            return 0;
        }

        /*
         * Every valid volume descriptor has CD001
         * and version 1.
         */
        if (buffer[1] != 'C' ||
            buffer[2] != 'D' ||
            buffer[3] != '0' ||
            buffer[4] != '0' ||
            buffer[5] != '1' ||
            buffer[6] != 1) {

            kprintf(
                "ISO: skipping invalid descriptor at block %u\n",
                block
            );

            continue;
        }

        unsigned descriptor_type = buffer[0];

        kprintf(
            "ISO: descriptor block=%u type=%u\n",
            block,
            descriptor_type
        );

        /*
         * Volume descriptor terminator.
         */
        if (descriptor_type == 255) {
            kprintf("ISO: descriptor terminator found\n");
            break;
        }

        /*
         * Ignore supplementary and boot descriptors.
         */
        if (descriptor_type != 1 || found_primary)
            continue;

        unsigned logical_block_size;

        if (!iso_read_both32(buffer + 80, &volume_blocks)) {
            kprintf("ISO ERROR: invalid volume block count\n");
            return 0;
        }

        if (!iso_read_both16(
                buffer + 128,
                &logical_block_size)) {
            kprintf("ISO ERROR: invalid logical block size\n");
            return 0;
        }

        kprintf(
            "ISO: volume blocks=%u block size=%u\n",
            volume_blocks,
            logical_block_size
        );

        if (logical_block_size != ISO_SECTOR_SIZE) {
            kprintf("ISO ERROR: unsupported block size\n");
            return 0;
        }

        if (!volume_blocks ||
            volume_blocks > ISO_MAX_VOLUME_BLOCKS) {
            kprintf("ISO ERROR: invalid volume size\n");
            return 0;
        }

        if (volume_blocks > device_blocks) {
            kprintf(
                "ISO ERROR: volume exceeds device (%u > %u)\n",
                volume_blocks,
                device_blocks
            );
            return 0;
        }

        /*
         * Set volume size before parsing root record,
         * because extent validation depends on it.
         */
        iso.volume_blocks = volume_blocks;

        if (!iso_parse_record(
                buffer + 156,
                ISO_SECTOR_SIZE - 156,
                &root)) {
            kprintf("ISO ERROR: invalid root record\n");
            return 0;
        }

        if (!(root.flags & ISO_FLAG_DIRECTORY)) {
            kprintf("ISO ERROR: root is not a directory\n");
            return 0;
        }

        kprintf(
            "ISO: root extent=%u size=%u\n",
            root.extent,
            root.size
        );

        found_primary = 1;
    }

    if (!found_primary) {
        kprintf("ISO ERROR: primary volume descriptor not found\n");
        return 0;
    }

    iso.volume_blocks = volume_blocks;
    iso.root = root;
    iso.mounted = 1;

    kprintf("ISO: mount successful\n");

    return 1;
}


int iso9660_is_mounted(void) {
    return iso.mounted;
}

int iso9660_stat(
    const char *path,
    unsigned *type,
    unsigned *size
) {
    IsoRecord record;

    if (!iso_resolve(path, &record))
        return 0;

    if (type) {
        *type = (record.flags & ISO_FLAG_DIRECTORY)
            ? VFS_DIRECTORY
            : VFS_FILE;
    }

    if (size)
        *size = record.size;

    return 1;
}

int iso9660_read_at(
    const char *path,
    unsigned offset,
    char *buffer,
    unsigned size
) {
    if (!iso.mounted || (!buffer && size))
        return -1;

    if (offset > 0x7FFFFFFFu ||
        size > 0x7FFFFFFFu - offset)
        return -1;

    IsoRecord record;

    if (!iso_resolve(path, &record))
        return -1;

    if (record.flags & ISO_FLAG_DIRECTORY)
        return -1;

    if (offset >= record.size || size == 0)
        return 0;

    unsigned remaining = record.size - offset;

    if (size > remaining)
        size = remaining;

    unsigned absolute =
        record.extent * ISO_SECTOR_SIZE + offset;

    unsigned char sector[DEVICE_SECTOR];
    unsigned copied = 0;

    while (copied < size) {
        unsigned lba = absolute / DEVICE_SECTOR;
        unsigned sector_offset =
            absolute % DEVICE_SECTOR;

        if (lba >= iso.device.sector_count)
            return copied ? (int)copied : -1;

        if (!iso.device.read(
                iso.device.id,
                lba,
                1,
                sector))
            return copied ? (int)copied : -1;

        unsigned amount =
            iso_min(
                size - copied,
                DEVICE_SECTOR - sector_offset
            );

        for (unsigned i = 0; i < amount; ++i)
            buffer[copied + i] =
                (char)sector[sector_offset + i];

        copied += amount;
        absolute += amount;
    }

    return (int)copied;
}

int iso9660_read(
    const char *path,
    char *buffer,
    unsigned capacity
) {
    unsigned size = 0;
    unsigned type = 0;

    if (!iso9660_stat(path, &type, &size))
        return -1;

    if (type != VFS_FILE || size > capacity)
        return -1;

    return iso9660_read_at(path, 0, buffer, size);
}

int iso9660_list(
    const char *path,
    struct vfs_dirent *entries,
    unsigned capacity
) {
    IsoRecord directory;

    if (!iso_resolve(path, &directory))
        return -1;

    if (!(directory.flags & ISO_FLAG_DIRECTORY))
        return -1;

    unsigned blocks =
        directory.size / ISO_SECTOR_SIZE;

    if (directory.size % ISO_SECTOR_SIZE)
        ++blocks;

    unsigned count = 0;
    unsigned char buffer[ISO_SECTOR_SIZE];

    for (unsigned block = 0; block < blocks; ++block) {
        if (!iso_read_block(
                directory.extent + block,
                buffer))
            return -1;

        unsigned remaining =
            directory.size - block * ISO_SECTOR_SIZE;

        unsigned limit =
            iso_min(remaining, ISO_SECTOR_SIZE);

        unsigned offset = 0;

        while (offset < limit) {
            unsigned length = buffer[offset];

            if (!length)
                break;

            if (length > limit - offset)
                return -1;

            IsoRecord record;

            if (!iso_parse_record(
                    buffer + offset,
                    limit - offset,
                    &record))
                return -1;

            /*
             * Ignore "." and "..".
             */
            if (!(record.name_length == 1 &&
                  (record.name[0] == 0 ||
                   record.name[0] == 1))) {

                unsigned name_length = 0;

                while (name_length < record.name_length &&
                       record.name[name_length] != ';')
                    ++name_length;

                if (name_length &&
                    record.name[name_length - 1] == '.')
                    --name_length;

                /*
                 * VFS dirent names have a fixed
                 * maximum length.
                 */
                if (name_length > 0 &&
                    name_length < VFS_NAME_MAX) {

                    if (count < capacity && entries) {
                        for (unsigned i = 0; i < name_length; ++i)
                            entries[count].name[i] =
                                (char)record.name[i];

                        entries[count].name[name_length] = '\0';

                        entries[count].type =
                            (record.flags & ISO_FLAG_DIRECTORY)
                                ? VFS_DIRECTORY
                                : VFS_FILE;

                        entries[count].size = record.size;
                    }

                    ++count;
                }
            }

            offset += length;
        }
    }

    return (int)count;
}

/* ISO9660 is read-only. */

static int iso_driver_create(void *, const char *) {
    return 0;
}

static int iso_driver_mkdir(void *, const char *) {
    return 0;
}

static int iso_driver_remove(void *, const char *) {
    return 0;
}

static int iso_driver_write(
    void *,
    const char *,
    const char *,
    unsigned
) {
    return 0;
}

static int iso_driver_write_at(
    void *,
    const char *,
    unsigned,
    const char *,
    unsigned
) {
    return -1;
}

static int iso_driver_truncate(
    void *,
    const char *,
    unsigned
) {
    return 0;
}

static int iso_driver_rename(
    void *,
    const char *,
    const char *
) {
    return 0;
}

static int iso_driver_read(
    void *,
    const char *path,
    char *buffer,
    unsigned capacity
) {
    return iso9660_read(path, buffer, capacity);
}

static int iso_driver_read_at(
    void *,
    const char *path,
    unsigned offset,
    char *buffer,
    unsigned size
) {
    return iso9660_read_at(path, offset, buffer, size);
}

static int iso_driver_list(
    void *,
    const char *path,
    struct vfs_dirent *entries,
    unsigned capacity
) {
    return iso9660_list(path, entries, capacity);
}

static int iso_driver_stat(
    void *,
    const char *path,
    unsigned *type,
    unsigned *size
) {
    return iso9660_stat(path, type, size);
}

static const vfs_fs_ops iso_operations = {
    iso_driver_create,
    iso_driver_mkdir,
    iso_driver_remove,
    iso_driver_write,
    iso_driver_read,
    iso_driver_list,
    iso_driver_stat,
    iso_driver_read_at,
    iso_driver_write_at,
    iso_driver_truncate,
    iso_driver_rename
};

const struct vfs_fs_ops *iso9660_get_operations(void) {
    return &iso_operations;
}
