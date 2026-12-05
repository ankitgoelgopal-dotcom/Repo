#ifndef QAR_ATA_H
#define QAR_ATA_H
#include <stdint.h>
int      ata_init(void);                                    /* primary master, PIO, 28-bit LBA: 0 = disk found */
uint32_t ata_sectors(void);
int      ata_read(uint32_t lba, uint32_t count, void *buf);   /* 0 or -errno */
int      ata_write(uint32_t lba, uint32_t count, const void *buf);
int      ata_flush(void);
#endif
