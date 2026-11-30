#ifndef PARALLAX_ISO9660_H
#define PARALLAX_ISO9660_H

#include "fs/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Mount an ISO9660 filesystem from a registered block device.
 * The block device uses 512-byte sectors.
 */
int iso9660_mount(unsigned device_index);

int iso9660_is_mounted(void);

int iso9660_list(
    const char *path,
    struct vfs_dirent *entries,
    unsigned capacity
);

int iso9660_stat(
    const char *path,
    unsigned *type,
    unsigned *size
);

int iso9660_read(
    const char *path,
    char *buffer,
    unsigned capacity
);

int iso9660_read_at(
    const char *path,
    unsigned offset,
    char *buffer,
    unsigned size
);

/* Returns the operations table for vfs_mount(). */
const struct vfs_fs_ops *iso9660_get_operations(void);

#ifdef __cplusplus
}
#endif

#endif
