#ifndef __UMD9660_DRIVER_H__
#define __UMD9660_DRIVER_H__

#define SECTOR_SIZE 0x0800

void VshCtrlSetUmdFile(const char *file);
void VshCtrlCloseUmdHandle(void);

int Umd9660ReadSectors(int lba, int nsectors, void *buf);

#endif
