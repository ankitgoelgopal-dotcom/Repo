/* ATA PIO driver: primary channel, master drive, 28-bit LBA, polling (no interrupts, no DMA). Used by the FAT32 driver. */
#include "kernel.h"
#include "ata.h"
#include "os_abi.h"

#define IO   0x1F0
#define CTL  0x3F6
#define ST_ERR 0x01
#define ST_DRQ 0x08
#define ST_DF  0x20
#define ST_BSY 0x80

static uint32_t total;

static inline void insw(uint16_t p, void *a, uint32_t n)        { __asm__ volatile("cld; rep insw" : "+D"(a), "+c"(n) : "d"(p) : "memory"); }
static inline void outsw(uint16_t p, const void *a, uint32_t n) { __asm__ volatile("cld; rep outsw" : "+S"(a), "+c"(n) : "d"(p) : "memory"); }
static void delay400(void) { for (int i = 0; i < 4; i++) inb(CTL); }

/* wait until BSY clears (and DRQ is set if want_drq); bounded so a dead drive cannot hang the kernel */
static int wait(int want_drq) {
    for (long i = 0; i < 5000000; i++) {
        uint8_t s = inb(IO + 7);
        if (s & ST_BSY) continue;
        if (s & (ST_ERR | ST_DF)) return -QAR_EIO;
        if (!want_drq || (s & ST_DRQ)) return 0;
    }
    return -QAR_EIO;
}

int ata_init(void) {
    outb(CTL, 0x02);                                   /* nIEN: no interrupts, we poll */
    if (inb(IO + 7) == 0xFF) return -1;                /* floating bus: no controller */
    outb(IO + 6, 0xA0); delay400();
    outb(IO + 2, 0); outb(IO + 3, 0); outb(IO + 4, 0); outb(IO + 5, 0);
    outb(IO + 7, 0xEC); delay400();                    /* IDENTIFY */
    if (inb(IO + 7) == 0) return -1;                   /* no drive */
    for (long i = 0; i < 5000000; i++) { if (!(inb(IO + 7) & ST_BSY)) break; }
    if (inb(IO + 4) || inb(IO + 5)) return -1;         /* ATAPI / SATA signature: not a plain ATA disk */
    if (wait(1)) return -1;
    uint16_t id[256]; insw(IO, id, 256);
    if (!(id[49] & (1 << 9))) return -1;               /* no LBA */
    total = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    if (total > 0x0FFFFFFF) total = 0x0FFFFFFF;
    return total ? 0 : -1;
}
uint32_t ata_sectors(void) { return total; }

static int rw(int wr, uint32_t lba, void *buf) {
    outb(IO + 6, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));
    outb(IO + 2, 1); outb(IO + 3, (uint8_t)lba); outb(IO + 4, (uint8_t)(lba >> 8)); outb(IO + 5, (uint8_t)(lba >> 16));
    outb(IO + 7, wr ? 0x30 : 0x20); delay400();
    int rc = wait(1); if (rc) return rc;
    if (wr) { outsw(IO, buf, 256); return wait(0); }
    insw(IO, buf, 256); return 0;
}
int ata_read(uint32_t lba, uint32_t count, void *buf) {
    if (!total || lba >= total || count > total - lba) return -QAR_EIO;
    for (uint32_t i = 0; i < count; i++) { int rc = rw(0, lba + i, (uint8_t *)buf + i * 512); if (rc) return rc; }
    return 0;
}
int ata_write(uint32_t lba, uint32_t count, const void *buf) {
    if (!total || lba >= total || count > total - lba) return -QAR_EIO;
    for (uint32_t i = 0; i < count; i++) { int rc = rw(1, lba + i, (void *)((const uint8_t *)buf + i * 512)); if (rc) return rc; }
    return 0;
}
int ata_flush(void) {
    if (!total) return 0;
    outb(IO + 6, 0xE0); outb(IO + 7, 0xE7); delay400();
    return wait(0);
}
