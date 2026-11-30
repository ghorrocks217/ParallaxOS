#ifndef PARALLAX_EXT2_H
#define PARALLAX_EXT2_H

#include "fs/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

int ext2_mount(unsigned device_index);
int ext2_is_mounted(void);

int ext2_list(
    const char *path,
    struct vfs_dirent *entries,
    unsigned capacity
);

int ext2_stat(
    const char *path,
    unsigned *type,
    unsigned *size
);

int ext2_read(
    const char *path,
    char *buffer,
    unsigned capacity
);

int ext2_read_at(
    const char *path,
    unsigned offset,
    char *buffer,
    unsigned size
);

const struct vfs_fs_ops *ext2_get_operations(void);

#ifdef __cplusplus
}
#endif

#endif
