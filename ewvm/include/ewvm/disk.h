/* Block image layer: raw file disk with write-back cache, plus a
 * read-only wrapper around an ISO9660 image. */
#ifndef EWVM_DISK_H
#define EWVM_DISK_H

#include <stdint.h>
#include <ewvm/ewvm.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ewvm_disk ewvm_disk_t;

/* Opens (or creates) the backing file described by cfg. */
int  disk_open(ewvm_disk_t** out, const ewvm_disk_cfg_t* cfg,
		char* err, size_t errlen);
void disk_close(ewvm_disk_t* d);
void disk_flush(ewvm_disk_t* d);

uint64_t disk_size(const ewvm_disk_t* d);        /* bytes */
uint32_t disk_sector_size(const ewvm_disk_t* d); /* 512 */
int      disk_is_read_only(const ewvm_disk_t* d);

/* Sector-granular access (logical sectors of disk_sector_size()). */
int disk_read(ewvm_disk_t* d, uint64_t lba, void* buf, uint32_t count);
int disk_write(ewvm_disk_t* d, uint64_t lba, const void* buf, uint32_t count);

/* Byte-granular IO (used by ISO9660 and virtio-blk). */
int disk_pread(ewvm_disk_t* d, uint64_t off, void* buf, uint32_t len);
int disk_pwrite(ewvm_disk_t* d, uint64_t off, const void* buf, uint32_t len);

int  disk_has_iso(const ewvm_disk_t* d);
int  disk_iso_find(ewvm_disk_t* d, const char* path, uint64_t* lba,
		uint64_t* size);
int  disk_iso_read(ewvm_disk_t* d, const char* path, void* buf,
		uint64_t max, uint64_t* size);

/* Boot discovery on an ISO9660 image: finds kernel/initrd/cmdline. */
typedef struct {
	int  found;
	char kernel[128];   /* path inside the ISO */
	char initrd[128];
	char cmdline[256];
} ewvm_boot_info_t;

int disk_iso_probe_boot(ewvm_disk_t* d, ewvm_boot_info_t* info);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_DISK_H */
