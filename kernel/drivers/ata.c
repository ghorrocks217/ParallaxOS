#include "drivers/ata.h"

extern void kprintf(const char *format, ...);

#define PRIMARY_IO    0x1F0
#define PRIMARY_CTL   0x3F6
#define SECONDARY_IO  0x170
#define SECONDARY_CTL 0x376

#define ATA_READ_PIO       0x20
#define ATA_WRITE_PIO      0x30
#define ATA_CACHE_FLUSH    0xE7
#define ATA_LBA28_MAX      0x0FFFFFFF

#define ATA_DATA      0
#define ATA_ERROR     1
#define ATA_SECCOUNT  2
#define ATA_LBA0      3
#define ATA_LBA1      4
#define ATA_LBA2      5
#define ATA_HDDEVSEL  6
#define ATA_COMMAND   7
#define ATA_STATUS    7

#define ATA_FEATURES  1
#define ATA_IDENTIFY  0xEC
#define ATA_IDENTIFY_PACKET 0xA1
#define ATA_PACKET          0xA0

#define ATAPI_SECTOR_SIZE   2048
#define ATAPI_SUBSECTORS    (ATAPI_SECTOR_SIZE / 512)   /* 512-byte sectors per CD sector */

#define ATA_BSY 0x80
#define ATA_DRQ 0x08
#define ATA_ERR 0x01
#define ATA_DF  0x20

static ata_device_info devices[ATA_DEVICE_COUNT];

static inline void outw(unsigned short port, unsigned short value) {
    __asm__ volatile("outw %0, %1" : : "a"(value), "Nd"(port));
}

static inline void outb(unsigned short port, unsigned char value) {
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline unsigned char inb(unsigned short port) {
    unsigned char value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline unsigned short inw(unsigned short port) {
    unsigned short value;
    __asm__ volatile("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void delay_400ns(unsigned short control) {
    for (int i = 0; i < 4; ++i)
        (void)inb(control);
}

static int wait_ready(unsigned short io) {
    for (unsigned i = 0; i < 1000000; ++i) {
        unsigned char status = inb(io + ATA_STATUS);

        if (status == 0 || status == 0xFF)
            return 0;

        if (!(status & ATA_BSY))
            return 1;
    }

    return 0;
}

static int wait_drq(unsigned short io) {
    for (unsigned i = 0; i < 1000000; ++i) {
        unsigned char status = inb(io + ATA_STATUS);

        if (status == 0 || status == 0xFF)
            return 0;

        if (status & (ATA_ERR | ATA_DF))
            return 0;

        if (!(status & ATA_BSY) && (status & ATA_DRQ))
            return 1;
    }

    return 0;
}

/* =====================================================================
 * ATAPI (CD-ROM) support
 *
 * QEMU's media=cdrom (and every real optical drive) is an ATAPI device.
 * It aborts plain ATA IDENTIFY (0xEC) and answers with the signature
 * LBA1=0x14, LBA2=0xEB. It must be driven with IDENTIFY PACKET (0xA1)
 * and the PACKET command (0xA0), which carries a 12-byte SCSI CDB.
 *
 * To keep the filesystem layer unchanged, an ATAPI disc is exposed as a
 * device of 512-byte sectors (4 per 2048-byte CD sector); the translation
 * happens in atapi_read_sectors() below.
 * ===================================================================== */

static unsigned char atapi_bounce[ATAPI_SECTOR_SIZE];

/* Wait until BSY and DRQ are both clear (device idle, ready for PACKET). */
static int atapi_wait_idle(unsigned short io) {
    for (unsigned i = 0; i < 1000000; ++i) {
        unsigned char status = inb(io + ATA_STATUS);

        if (status == 0 || status == 0xFF)
            return 0;

        if (!(status & (ATA_BSY | ATA_DRQ)))
            return 1;
    }

    return 0;
}

/*
 * Send one 12-byte packet and read back the data-in phase (PIO).
 * Returns the number of bytes the device transferred, or 0 on failure.
 * At most buffer_bytes are stored; any extra is read and discarded.
 */
static unsigned atapi_send_packet(
    const ata_device_info *dev,
    const unsigned char packet[12],
    void *buffer,
    unsigned buffer_bytes
) {
    unsigned short io = (unsigned short)dev->io_base;
    unsigned short control = (unsigned short)dev->control_base;

    outb(io + ATA_HDDEVSEL, (unsigned char)(0xA0 | (dev->drive << 4)));
    delay_400ns(control);

    if (!atapi_wait_idle(io))
        return 0;

    outb(control, 0x02);                       /* nIEN: we poll, no IRQs   */
    outb(io + ATA_FEATURES, 0);                /* PIO transfer, no DMA     */
    outb(io + ATA_LBA1, ATAPI_SECTOR_SIZE & 0xFF);          /* max byte    */
    outb(io + ATA_LBA2, (ATAPI_SECTOR_SIZE >> 8) & 0xFF);   /* count/DRQ   */
    outb(io + ATA_COMMAND, ATA_PACKET);
    delay_400ns(control);

    /* Device raises DRQ when it wants the 12-byte command packet. */
    if (!wait_drq(io))
        return 0;

    for (unsigned i = 0; i < 6; ++i) {
        unsigned short word =
            (unsigned short)(packet[i * 2] |
                             (packet[i * 2 + 1] << 8));
        outw(io + ATA_DATA, word);
    }

    delay_400ns(control);

    /* Wait for the data-in phase (BSY clear, DRQ set) or an error. */
    unsigned char status = 0;
    int got_data = 0;

    for (unsigned i = 0; i < 4000000; ++i) {
        status = inb(io + ATA_STATUS);

        if (status == 0 || status == 0xFF)
            return 0;

        if (status & ATA_BSY)
            continue;

        if (status & (ATA_ERR | ATA_DF))
            return 0;

        if (status & ATA_DRQ) {
            got_data = 1;
            break;
        }
    }

    if (!got_data)
        return 0;

    /* The device tells us how many bytes it is about to send. */
    unsigned count =
        (unsigned)inb(io + ATA_LBA1) |
        ((unsigned)inb(io + ATA_LBA2) << 8);

    if (count == 0)
        return 0;

    unsigned char *out = (unsigned char *)buffer;

    for (unsigned i = 0; i < count; i += 2) {
        unsigned short word = inw(io + ATA_DATA);

        if (out && i < buffer_bytes)
            out[i] = (unsigned char)(word & 0xFF);

        if (out && i + 1 < buffer_bytes)
            out[i + 1] = (unsigned char)(word >> 8);
    }

    delay_400ns(control);

    /* Command must finish cleanly: BSY clear, no error. */
    for (unsigned i = 0; i < 1000000; ++i) {
        status = inb(io + ATA_STATUS);

        if (status == 0 || status == 0xFF)
            return 0;

        if (status & ATA_BSY)
            continue;

        if (status & (ATA_ERR | ATA_DF))
            return 0;

        return count;
    }

    return 0;
}

static unsigned atapi_be32(const unsigned char *p) {
    return ((unsigned)p[0] << 24) |
           ((unsigned)p[1] << 16) |
           ((unsigned)p[2] << 8)  |
            (unsigned)p[3];
}

/* READ CAPACITY(10). Retried: the first command after power-up or a media
 * change commonly fails once with UNIT ATTENTION / NOT READY. */
static int atapi_read_capacity(
    const ata_device_info *dev,
    unsigned *blocks,
    unsigned *block_size
) {
    static const unsigned char packet[12] = { 0x25 };
    unsigned char data[8];

    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        if (atapi_send_packet(dev, packet, data, sizeof(data)) == 8) {
            unsigned last = atapi_be32(data);

            if (last == 0xFFFFFFFFu)
                return 0;

            *blocks = last + 1;
            *block_size = atapi_be32(data + 4);
            return 1;
        }

        for (unsigned d = 0; d < 20000; ++d)
            (void)inb(dev->control_base);
    }

    return 0;
}

/* Read one native 2048-byte CD sector with READ(10). */
static int atapi_read_block(
    const ata_device_info *dev,
    unsigned block,
    void *buffer
) {
    unsigned char packet[12] = {
        0x28, 0,
        (unsigned char)(block >> 24),
        (unsigned char)(block >> 16),
        (unsigned char)(block >> 8),
        (unsigned char)block,
        0, 0, 1,            /* transfer length: 1 block */
        0, 0, 0
    };

    return atapi_send_packet(dev, packet, buffer, ATAPI_SECTOR_SIZE)
           == ATAPI_SECTOR_SIZE;
}

/* Present the disc as 512-byte sectors on top of 2048-byte CD sectors. */
static int atapi_read_sectors(
    const ata_device_info *dev,
    unsigned lba,
    unsigned count,
    void *buffer
) {
    unsigned char *out = (unsigned char *)buffer;

    while (count) {
        unsigned block = lba / ATAPI_SUBSECTORS;
        unsigned first = lba % ATAPI_SUBSECTORS;
        unsigned take = ATAPI_SUBSECTORS - first;

        if (take > count)
            take = count;

        if (first == 0 && take == ATAPI_SUBSECTORS) {
            if (!atapi_read_block(dev, block, out))
                return 0;
        } else {
            if (!atapi_read_block(dev, block, atapi_bounce))
                return 0;

            for (unsigned i = 0; i < take * 512; ++i)
                out[i] = atapi_bounce[first * 512 + i];
        }

        out += take * 512;
        lba += take;
        count -= take;
    }

    return 1;
}

static void identify_atapi(
    unsigned index,
    ata_device_info *dev,
    unsigned short io,
    unsigned short control
) {
    outb(io + ATA_COMMAND, ATA_IDENTIFY_PACKET);
    delay_400ns(control);

    if (!wait_ready(io) || !wait_drq(io))
        return;

    unsigned short data[256];

    for (unsigned i = 0; i < 256; ++i)
        data[i] = inw(io + ATA_DATA);

    /* word 0: bits 15:14 = 10b means ATAPI; bits 12:8 = 5 means CD-ROM */
    if ((data[0] & 0xC000) != 0x8000 ||
        ((data[0] >> 8) & 0x1F) != 0x05)
        return;

    for (unsigned i = 0; i < 20; ++i) {
        dev->model[i * 2]     = (char)(data[27 + i] >> 8);
        dev->model[i * 2 + 1] = (char)(data[27 + i] & 0xFF);
    }
    dev->model[40] = '\0';

    dev->atapi = 1;

    unsigned blocks = 0, block_size = 0;

    if (!atapi_read_capacity(dev, &blocks, &block_size)) {
        kprintf("ATAPI %u: no readable disc\n", index);
        dev->atapi = 0;
        return;
    }

    if (block_size != ATAPI_SECTOR_SIZE ||
        blocks == 0 ||
        blocks > 0x3FFFFFFFu) {
        kprintf("ATAPI %u: unsupported disc geometry\n", index);
        dev->atapi = 0;
        return;
    }

    dev->sectors = blocks * ATAPI_SUBSECTORS;
    dev->present = 1;
}

static void identify_device(
    unsigned index,
    unsigned short io,
    unsigned short control,
    unsigned drive
) {
    ata_device_info *dev = &devices[index];

    dev->present = 0;
    dev->atapi = 0;
    dev->io_base = io;
    dev->control_base = control;
    dev->drive = drive;

    outb(control, 0x02);

    outb(io + ATA_HDDEVSEL, 0xA0 | (drive << 4));
    delay_400ns(control);

    outb(io + ATA_SECCOUNT, 0);
    outb(io + ATA_LBA0, 0);
    outb(io + ATA_LBA1, 0);
    outb(io + ATA_LBA2, 0);

    outb(io + ATA_COMMAND, ATA_IDENTIFY);

    unsigned char status = inb(io + ATA_STATUS);

    if (status == 0 || status == 0xFF)
        return;

    if (!wait_ready(io))
        return;

    unsigned char sig_lo = inb(io + ATA_LBA1);
    unsigned char sig_hi = inb(io + ATA_LBA2);

    /* 0x14/0xEB = ATAPI (CD-ROM): needs IDENTIFY PACKET + PACKET commands. */
    if (sig_lo == 0x14 && sig_hi == 0xEB) {
        identify_atapi(index, dev, io, control);
        return;
    }

    /* Any other nonzero signature isn't a plain ATA disk. */
    if (sig_lo != 0 || sig_hi != 0)
        return;

    if (!wait_drq(io))
        return;

    unsigned short data[256];

    for (unsigned i = 0; i < 256; ++i)
        data[i] = inw(io + ATA_DATA);

    unsigned sectors =
        (unsigned)data[60] |
        ((unsigned)data[61] << 16);

    if (!sectors)
        return;

    dev->sectors = sectors;
    dev->present = 1;

    for (unsigned i = 0; i < 20; ++i) {
        dev->model[i * 2] =
            (char)(data[27 + i] >> 8);

        dev->model[i * 2 + 1] =
            (char)(data[27 + i] & 0xFF);
    }

    dev->model[40] = '\0';
}

void ata_init(void) {
    for (unsigned i = 0; i < ATA_DEVICE_COUNT; ++i) {
        devices[i].present = 0;
        devices[i].sectors = 0;
        devices[i].model[0] = '\0';
    }

    identify_device(0, PRIMARY_IO, PRIMARY_CTL, 0);
    identify_device(1, PRIMARY_IO, PRIMARY_CTL, 1);
    identify_device(2, SECONDARY_IO, SECONDARY_CTL, 0);
    identify_device(3, SECONDARY_IO, SECONDARY_CTL, 1);
}

unsigned ata_device_count(void) {
    unsigned count = 0;

    for (unsigned i = 0; i < ATA_DEVICE_COUNT; ++i)
        if (devices[i].present)
            ++count;

    return count;
}

int ata_get_device(unsigned index, ata_device_info *out) {
    if (index >= ATA_DEVICE_COUNT || !out ||
        !devices[index].present)
        return 0;

    *out = devices[index];
    return 1;
}

static int ata_wait_not_busy(unsigned short io) {
    for (unsigned i = 0; i < 1000000; ++i) {
        unsigned char status = inb(io + ATA_STATUS);

        /* No device or floating bus. */
        if (status == 0x00 || status == 0xFF)
            return 0;

        /* BSY must clear before examining other status bits. */
        if (status & ATA_BSY)
            continue;

        if (status & (ATA_ERR | ATA_DF))
            return 0;

        return 1;
    }

    return 0;
}

static int ata_wait_data(unsigned short io) {
    for (unsigned i = 0; i < 1000000; ++i) {
        unsigned char status = inb(io + ATA_STATUS);

        if (status == 0 || status == 0xFF)
            return 0;

        if (status & ATA_BSY)
            continue;

        if (status & (ATA_ERR | ATA_DF))
            return 0;

        if (status & ATA_DRQ)
            return 1;
    }

    return 0;
}

static int ata_validate_request(
    unsigned device,
    unsigned lba,
    unsigned count,
    ata_device_info **out
) {
    if (device >= ATA_DEVICE_COUNT || !count || count > 255)
        return 0;

    ata_device_info *dev = &devices[device];

    if (!dev->present)
        return 0;

    if (lba > ATA_LBA28_MAX)
        return 0;

    if (count - 1 > ATA_LBA28_MAX - lba)
        return 0;

    if (lba >= dev->sectors || count > dev->sectors - lba)
        return 0;

    *out = dev;
    return 1;
}



int ata_read_sectors(
    unsigned device,
    unsigned lba,
    unsigned count,
    void *buffer
) {
    ata_device_info *dev;

    if (!buffer ||
        !ata_validate_request(device, lba, count, &dev)) {
        kprintf("ATA READ: invalid request\n");
        return 0;
    }

    if (dev->atapi)
        return atapi_read_sectors(dev, lba, count, buffer);

    unsigned short io = (unsigned short)dev->io_base;
    unsigned short control = (unsigned short)dev->control_base;

    /*
     * Select the device and LBA28 addressing mode.
     */
    outb(io + ATA_HDDEVSEL,
         (unsigned char)(
             0xE0 |
             (dev->drive << 4) |
             ((lba >> 24) & 0x0F)
         ));

    delay_400ns(control);

    /*
     * Check whether the selected device responds.
     */
    unsigned char status = inb(io + ATA_STATUS);

    if (status == 0x00 || status == 0xFF) {
        kprintf("ATA READ: device not responding. status=");
        kprintf("%x", (unsigned)status);
        kprintf("\n");
        return 0;
    }

    /*
     * Wait for BSY to clear.
     */
    if (!ata_wait_not_busy(io)) {
        kprintf("ATA READ: device not ready. status=");
        kprintf("%x", (unsigned)inb(io + ATA_STATUS));
        kprintf("\n");
        return 0;
    }

    /*
     * Configure the LBA28 request.
     */
    outb(io + ATA_SECCOUNT, (unsigned char)count);
    outb(io + ATA_LBA0, (unsigned char)lba);
    outb(io + ATA_LBA1, (unsigned char)(lba >> 8));
    outb(io + ATA_LBA2, (unsigned char)(lba >> 16));

    /*
     * Issue READ SECTORS.
     */
    outb(io + ATA_COMMAND, ATA_READ_PIO);

    unsigned short *destination = (unsigned short *)buffer;

    /*
     * Read each requested 512-byte sector.
     */
    for (unsigned sector = 0; sector < count; ++sector) {
        if (!ata_wait_data(io)) {
            kprintf("ATA READ: data request failed. sector=");
            kprintf("%u", sector);
            kprintf(" status=");
            kprintf("%x", (unsigned)inb(io + ATA_STATUS));
            kprintf(" error=");
            kprintf("%x", (unsigned)inb(io + ATA_ERROR));
            kprintf("\n");
            return 0;
        }

        for (unsigned word = 0; word < 256; ++word) {
            *destination++ = inw(io + ATA_DATA);
        }

        delay_400ns(control);
    }

    /*
     * Wait for the command to finish.
     */
    if (!ata_wait_not_busy(io)) {
        kprintf("ATA READ: completion failed. status=");
        kprintf("%x", (unsigned)inb(io + ATA_STATUS));
        kprintf(" error=");
        kprintf("%x", (unsigned)inb(io + ATA_ERROR));
        kprintf("\n");
        return 0;
    }

    return 1;
}

int ata_write_sectors(
    unsigned device,
    unsigned lba,
    unsigned count,
    const void *buffer
) {
    ata_device_info *dev;

    if (!buffer ||
        !ata_validate_request(device, lba, count, &dev))
        return 0;

    if (dev->atapi)
        return 0;               /* optical media is read-only */

    unsigned short io = (unsigned short)dev->io_base;

    if (!ata_wait_not_busy(io))
        return 0;

    outb(io + ATA_HDDEVSEL,
         0xE0 | (dev->drive << 4) | ((lba >> 24) & 0x0F));

    delay_400ns((unsigned short)dev->control_base);

    outb(io + ATA_SECCOUNT, (unsigned char)count);
    outb(io + ATA_LBA0, (unsigned char)lba);
    outb(io + ATA_LBA1, (unsigned char)(lba >> 8));
    outb(io + ATA_LBA2, (unsigned char)(lba >> 16));
    outb(io + ATA_COMMAND, ATA_WRITE_PIO);

    const unsigned short *source =
        (const unsigned short *)buffer;

    for (unsigned sector = 0; sector < count; ++sector) {
        if (!ata_wait_data(io))
            return 0;

        for (unsigned word = 0; word < 256; ++word)
            outw(io + ATA_DATA, *source++);
    }

    if (!ata_wait_not_busy(io))
        return 0;

    outb(io + ATA_COMMAND, ATA_CACHE_FLUSH);

    return ata_wait_not_busy(io);
}
