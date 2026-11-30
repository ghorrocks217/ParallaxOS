#ifndef PARALLAX_FS_TYPES_H
#define PARALLAX_FS_TYPES_H

#define FS_TYPE_UNKNOWN 0
#define FS_TYPE_FILE    1
#define FS_TYPE_DIR     2

#define FS_ATTR_READ_ONLY 0x01
#define FS_ATTR_HIDDEN    0x02
#define FS_ATTR_SYSTEM    0x04
#define FS_ATTR_ARCHIVE   0x20

struct fs_metadata {
    unsigned type;
    unsigned size;
    unsigned attributes;
};

#endif
