/* Block image layer: raw file disk with write-back cache + ISO9660. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include "internal.h"

#define DISK_SECTOR_SIZE  512u
#define DISK_BLOCK_SIZE   4096u
#define DISK_BLOCK_SHIFT  12u
#define DISK_CACHE_BLOCKS 64
#define ISO_SECTOR_SIZE   2048u

typedef struct {
	uint64_t block;
	uint64_t stamp;
	uint8_t  data[DISK_BLOCK_SIZE];
	int      valid;
	int      dirty;
} disk_cache_entry_t;

struct ewvm_disk {
	int      fd;
	int      read_only;
	int      is_iso;
	uint64_t size;
	uint32_t sector_size;
	disk_cache_entry_t cache[DISK_CACHE_BLOCKS];
	uint64_t stamp;
};

static void disk_err(char* err, size_t errlen, const char* msg) {
	if(err != NULL && errlen > 0)
		snprintf(err, errlen, "%s", msg);
}

static int pread_all(int fd, void* buf, size_t len, uint64_t off) {
	uint8_t* p = (uint8_t*)buf;
	while(len > 0) {
		ssize_t n = pread(fd, p, len, (off_t)off);
		if(n < 0) {
			if(errno == EINTR)
				continue;
			return -1;
		}
		if(n == 0)
			return 0;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 1;
}

static int pwrite_all(int fd, const void* buf, size_t len, uint64_t off) {
	const uint8_t* p = (const uint8_t*)buf;
	while(len > 0) {
		ssize_t n = pwrite(fd, p, len, (off_t)off);
		if(n < 0) {
			if(errno == EINTR)
				continue;
			return -1;
		}
		if(n == 0)
			return -1;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

/* ---- block cache --------------------------------------------------- */

static void cache_writeback(ewvm_disk_t* d, disk_cache_entry_t* e) {
	if(!e->valid || !e->dirty || d->read_only) {
		e->dirty = 0;
		return;
	}
	pwrite_all(d->fd, e->data, DISK_BLOCK_SIZE,
			e->block << DISK_BLOCK_SHIFT);
	e->dirty = 0;
}

static disk_cache_entry_t* cache_fetch(ewvm_disk_t* d, uint64_t block,
		int for_write) {
	disk_cache_entry_t* victim = NULL;
	uint64_t oldest = ~0ULL;
	for(int i = 0; i < DISK_CACHE_BLOCKS; i++) {
		disk_cache_entry_t* e = &d->cache[i];
		if(e->valid && e->block == block) {
			e->stamp = ++d->stamp;
			return e;
		}
		if(!e->valid) {
			victim = e;
			oldest = 0;
			continue;
		}
		if(!for_write && e->dirty)
			continue;
		if(e->stamp < oldest) {
			oldest = e->stamp;
			victim = e;
		}
	}
	if(victim == NULL)
		victim = &d->cache[0];
	cache_writeback(d, victim);
	victim->valid = 1;
	victim->dirty = 0;
	victim->block = block;
	victim->stamp = ++d->stamp;
	memset(victim->data, 0, DISK_BLOCK_SIZE);
	uint64_t off = block << DISK_BLOCK_SHIFT;
	if(off < d->size) {
		uint64_t avail = d->size - off;
		size_t want = avail < DISK_BLOCK_SIZE ?
			(size_t)avail : DISK_BLOCK_SIZE;
		if(pread_all(d->fd, victim->data, want, off) < 0) {
			victim->valid = 0;
			return NULL;
		}
	}
	return victim;
}

/* ---- public API ---------------------------------------------------- */

static int disk_create_sparse(const char* path, uint64_t target) {
	if(target == 0)
		target = 512ULL * 1024 * 1024;
	int fd = open(path, O_RDWR | O_CREAT, 0644);
	if(fd < 0)
		return -1;
	int ok = 0;
	/* Extend by writing the last byte: POSIX leaves a sparse file and
	 * EwokOS ext3 allocates only the touched block, while its ftruncate
	 * grows by zero-filling every byte (unusable for GiB-sized disks). */
	if(lseek(fd, (off_t)(target - 1), SEEK_SET) == (off_t)(target - 1)) {
		char z = 0;
		if(write(fd, &z, 1) == 1)
			ok = 1;
	}
	if(!ok && target <= 64ULL * 1024 * 1024 &&
			ftruncate(fd, (off_t)target) == 0)
		ok = 1;
	struct stat st;
	if(ok && (fstat(fd, &st) != 0 || (uint64_t)st.st_size != target))
		ok = 0;
	if(!ok || lseek(fd, 0, SEEK_SET) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int disk_open(ewvm_disk_t** out, const ewvm_disk_cfg_t* cfg,
		char* err, size_t errlen) {
	if(out == NULL || cfg == NULL || cfg->path[0] == '\0') {
		disk_err(err, errlen, "invalid disk configuration");
		return -1;
	}
	*out = NULL;
	ewvm_disk_t* d = (ewvm_disk_t*)calloc(1, sizeof(*d));
	if(d == NULL) {
		disk_err(err, errlen, "out of memory");
		return -1;
	}
	d->sector_size = DISK_SECTOR_SIZE;
	d->read_only = cfg->read_only || cfg->is_iso;
	d->is_iso = cfg->is_iso;

	int fd = open(cfg->path, d->read_only ? O_RDONLY : O_RDWR);
	if(fd < 0 && cfg->create && !d->read_only) {
		uint64_t target = cfg->create_size;
		if(target == 0)
			target = 512ULL * 1024 * 1024;
		fd = disk_create_sparse(cfg->path, target);
		if(fd >= 0) {
			vm_log(NULL, "disk: created %s (%llu bytes)",
				cfg->path, (unsigned long long)target);
		}
	}
	if(fd < 0) {
		free(d);
		char msg[300];
		snprintf(msg, sizeof(msg), "cannot open disk '%s'", cfg->path);
		disk_err(err, errlen, msg);
		return -1;
	}
	struct stat st;
	if(fstat(fd, &st) != 0) {
		close(fd);
		free(d);
		disk_err(err, errlen, "cannot stat disk image");
		return -1;
	}
	d->fd = fd;
	d->size = (uint64_t)st.st_size;
	if(!d->is_iso) {
		/* probe for ISO9660 signature even when auto-detected */
		uint8_t pvd[8];
		if(d->size >= 16 * ISO_SECTOR_SIZE + 8 &&
				pread_all(fd, pvd, 8, 16 * ISO_SECTOR_SIZE) == 1 &&
				memcmp(pvd + 1, "CD001", 5) == 0) {
			d->is_iso = 1;
			if(!cfg->create)
				d->read_only = 1;
		}
	}
	*out = d;
	return 0;
}

void disk_close(ewvm_disk_t* d) {
	if(d == NULL)
		return;
	disk_flush(d);
	if(d->fd >= 0)
		close(d->fd);
	free(d);
}

void disk_flush(ewvm_disk_t* d) {
	if(d == NULL)
		return;
	for(int i = 0; i < DISK_CACHE_BLOCKS; i++)
		cache_writeback(d, &d->cache[i]);
}

uint64_t disk_size(const ewvm_disk_t* d) {
	return d != NULL ? d->size : 0;
}

uint32_t disk_sector_size(const ewvm_disk_t* d) {
	return d != NULL ? d->sector_size : DISK_SECTOR_SIZE;
}

int disk_is_read_only(const ewvm_disk_t* d) {
	return d != NULL ? d->read_only : 1;
}

int disk_pread(ewvm_disk_t* d, uint64_t off, void* buf, uint32_t len) {
	if(d == NULL || buf == NULL)
		return -1;
	uint8_t* out = (uint8_t*)buf;
	while(len > 0) {
		if(off >= d->size) {
			memset(out, 0, len);
			return 0;
		}
		uint64_t block = off >> DISK_BLOCK_SHIFT;
		uint32_t boff = (uint32_t)(off & (DISK_BLOCK_SIZE - 1));
		uint32_t n = DISK_BLOCK_SIZE - boff;
		if(n > len)
			n = len;
		if((uint64_t)boff + n > d->size - (block << DISK_BLOCK_SHIFT)) {
			/* tail beyond EOF: cache fetch zero-fills, so still safe */
		}
		disk_cache_entry_t* e = cache_fetch(d, block, 0);
		if(e == NULL)
			return -1;
		memcpy(out, e->data + boff, n);
		out += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int disk_pwrite_raw(ewvm_disk_t* d, uint64_t off, const void* buf,
		uint32_t len) {
	if(d == NULL || buf == NULL || d->read_only)
		return -1;
	const uint8_t* in = (const uint8_t*)buf;
	while(len > 0) {
		if(off >= d->size)
			return -1;
		uint64_t block = off >> DISK_BLOCK_SHIFT;
		uint32_t boff = (uint32_t)(off & (DISK_BLOCK_SIZE - 1));
		uint32_t n = DISK_BLOCK_SIZE - boff;
		if(n > len)
			n = len;
		if(off + n > d->size)
			n = (uint32_t)(d->size - off);
		disk_cache_entry_t* e = cache_fetch(d, block, 1);
		if(e == NULL)
			return -1;
		memcpy(e->data + boff, in, n);
		e->dirty = 1;
		in += n;
		off += n;
		len -= n;
	}
	return 0;
}

int disk_pwrite(ewvm_disk_t* d, uint64_t off, const void* buf, uint32_t len) {
	return disk_pwrite_raw(d, off, buf, len);
}

int disk_read(ewvm_disk_t* d, uint64_t lba, void* buf, uint32_t count) {
	uint64_t bytes = (uint64_t)count * DISK_SECTOR_SIZE;
	if(bytes > 0xffffffffULL)
		return -1;
	return disk_pread(d, lba * DISK_SECTOR_SIZE, buf, (uint32_t)bytes);
}

int disk_write(ewvm_disk_t* d, uint64_t lba, const void* buf,
		uint32_t count) {
	uint64_t bytes = (uint64_t)count * DISK_SECTOR_SIZE;
	if(bytes > 0xffffffffULL)
		return -1;
	return disk_pwrite_raw(d, lba * DISK_SECTOR_SIZE, buf,
			(uint32_t)bytes);
}

/* ---- ISO9660 ------------------------------------------------------- */

typedef struct {
	uint32_t lba;
	uint32_t size;
	uint8_t  flags;
	char     name[160];
} iso_rec_t;

static uint32_t le32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int disk_has_iso(const ewvm_disk_t* d) {
	if(d == NULL)
		return 0;
	uint8_t buf[8];
	if(d->size < 16 * ISO_SECTOR_SIZE + 8)
		return 0;
	if(disk_pread((ewvm_disk_t*)d, 16 * ISO_SECTOR_SIZE, buf, 8) != 0)
		return 0;
	return buf[0] == 1 && memcmp(buf + 1, "CD001", 5) == 0;
}

typedef struct {
	uint32_t root_lba;
	uint32_t root_size;
	int      valid;
} iso_vol_t;

static int iso_volume(ewvm_disk_t* d, iso_vol_t* v) {
	memset(v, 0, sizeof(*v));
	if(!disk_has_iso(d))
		return -1;
	uint8_t* pvd = (uint8_t*)malloc(ISO_SECTOR_SIZE);
	if(pvd == NULL)
		return -1;
	if(disk_pread(d, 16 * ISO_SECTOR_SIZE, pvd, ISO_SECTOR_SIZE) != 0) {
		free(pvd);
		return -1;
	}
	iso_rec_t root;
	uint8_t nlen = pvd[156 + 32];
	if(nlen == 0 || (unsigned)(156 + 33 + (int)nlen) > ISO_SECTOR_SIZE) {
		free(pvd);
		return -1;
	}
	root.lba = le32(pvd + 156 + 2);
	root.size = le32(pvd + 156 + 10);
	v->root_lba = root.lba;
	v->root_size = root.size;
	v->valid = 1;
	free(pvd);
	return 0;
}

static int name_eq_iso(const char* rec, uint8_t nlen, const char* want) {
	/* strip ";version" suffix */
	uint8_t eff = nlen;
	for(uint8_t i = 0; i < nlen; i++) {
		if(rec[i] == ';') {
			eff = i;
			break;
		}
	}
	/* trailing '.' on extension-less names */
	if(eff > 0 && rec[eff - 1] == '.')
		eff--;
	size_t wlen = strlen(want);
	if(wlen != eff)
		return 0;
	for(size_t i = 0; i < wlen; i++) {
		char a = rec[i];
		char b = want[i];
		if(a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
		if(b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
		if(a != b)
			return 0;
	}
	return 1;
}

static int ci_eq(const char* a, const char* b) {
	while(*a != '\0' && *b != '\0') {
		char ca = *a, cb = *b;
		if(ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
		if(cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
		if(ca != cb)
			return 0;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

/* Extracts the Rock Ridge (SUSP) long name from a directory record's
 * system-use area, when present (modern Linux ISOs store names like
 * "vmlinuz-lts" that cannot be encoded in plain 8.3 ISO9660). */
static int rr_name(const uint8_t* rec, uint8_t rlen, uint8_t nlen,
		char* out, size_t outlen) {
	size_t off = 33 + nlen;
	if((nlen & 1u) == 0)
		off++; /* pad byte after even-length identifier */
	if(off >= rlen || outlen == 0)
		return 0;
	int got = 0;
	size_t len = 0;
	while(off + 4 <= rlen) {
		const uint8_t* e = rec + off;
		uint8_t elen = e[2];
		if(elen < 4 || off + elen > rlen)
			break;
		if(e[0] == 'N' && e[1] == 'M') {
			uint8_t fl = e[4];
			if(!(fl & 0x06)) { /* not CURRENT / PARENT */
				for(size_t i = 5; i < elen && len + 1 < outlen; i++)
					out[len++] = (char)e[i];
				got = 1;
			}
			if(!(fl & 0x01))
				break;
		} else if(e[0] == 'S' && e[1] == 'T') {
			break;
		}
		off += elen;
	}
	out[len] = '\0';
	return got;
}

/* Looks up a single component inside a directory extent. */
static int iso_find_in_dir(ewvm_disk_t* d, uint32_t dir_lba, uint32_t dir_size,
		const char* comp, iso_rec_t* out) {
	uint8_t sec[ISO_SECTOR_SIZE];
	uint32_t sectors = (dir_size + ISO_SECTOR_SIZE - 1) / ISO_SECTOR_SIZE;
	for(uint32_t s = 0; s < sectors; s++) {
		if(disk_pread(d, (uint64_t)(dir_lba + s) * ISO_SECTOR_SIZE, sec,
					ISO_SECTOR_SIZE) != 0)
			return -1;
		uint32_t pos = 0;
		while(pos + 33 <= ISO_SECTOR_SIZE) {
			uint8_t rlen = sec[pos];
			if(rlen == 0)
				break; /* padding to next sector */
			if(pos + rlen > ISO_SECTOR_SIZE)
				break;
			uint8_t nlen = sec[pos + 32];
			if(rlen >= 33 && 33 + nlen <= rlen) {
				const char* name = (const char*)(sec + pos + 33);
				char rr[256];
				int has_rr = rr_name(sec + pos, rlen, nlen, rr, sizeof(rr));
				int match = has_rr ? ci_eq(rr, comp) :
					name_eq_iso(name, nlen, comp);
				if(match) {
					uint8_t flags = sec[pos + 25];
					out->lba = le32(sec + pos + 2);
					out->size = le32(sec + pos + 10);
					out->flags = flags;
					size_t copy = nlen < sizeof(out->name) - 1 ?
						nlen : sizeof(out->name) - 1;
					memcpy(out->name, name, copy);
					out->name[copy] = '\0';
					return 0;
				}
			}
			pos += rlen;
		}
	}
	return -1;
}

int disk_iso_find(ewvm_disk_t* d, const char* path, uint64_t* lba,
		uint64_t* size) {
	iso_vol_t v;
	if(iso_volume(d, &v) != 0)
		return -1;
	uint32_t cur_lba = v.root_lba;
	uint32_t cur_size = v.root_size;
	iso_rec_t rec;
	memset(&rec, 0, sizeof(rec));
	const char* p = path;
	int found = 0;
	while(*p != '\0') {
		while(*p == '/')
			p++;
		if(*p == '\0')
			break;
		const char* start = p;
		while(*p != '\0' && *p != '/')
			p++;
		size_t clen = (size_t)(p - start);
		if(clen == 0 || clen >= 128)
			return -1;
		char comp[128];
		memcpy(comp, start, clen);
		comp[clen] = '\0';
		if(iso_find_in_dir(d, cur_lba, cur_size, comp, &rec) != 0)
			return -1;
		found = 1;
		if((rec.flags & 2u) != 0) {
			cur_lba = rec.lba;
			cur_size = rec.size;
		} else {
			/* file must be the last component */
			while(*p == '/')
				p++;
			if(*p != '\0')
				return -1;
		}
	}
	if(!found)
		return -1;
	if(lba != NULL)
		*lba = rec.lba;
	if(size != NULL)
		*size = rec.size;
	return 0;
}

int disk_iso_read(ewvm_disk_t* d, const char* path, void* buf,
		uint64_t max, uint64_t* size) {
	uint64_t lba = 0, fsize = 0;
	if(disk_iso_find(d, path, &lba, &fsize) != 0)
		return -1;
	if(size != NULL)
		*size = fsize;
	if(buf == NULL)
		return 0;
	if(fsize > max)
		return -1;
	uint64_t off = lba * ISO_SECTOR_SIZE;
	uint64_t done = 0;
	while(done < fsize) {
		uint32_t chunk = (uint32_t)(fsize - done);
		if(chunk > 0x100000u)
			chunk = 0x100000u;
		if(disk_pread(d, off + done, (uint8_t*)buf + done, chunk) != 0)
			return -1;
		done += chunk;
	}
	return 0;
}

/* Reads a text file from the ISO into a NUL terminated buffer. */
static int iso_read_text(ewvm_disk_t* d, const char* path, char* buf,
		uint32_t cap) {
	uint64_t lba = 0, size = 0;
	if(cap == 0 || disk_iso_find(d, path, &lba, &size) != 0)
		return -1;
	uint64_t want = size < cap - 1 ? size : cap - 1;
	if(disk_pread(d, lba * ISO_SECTOR_SIZE, buf, (uint32_t)want) != 0)
		return -1;
	buf[want] = '\0';
	return 0;
}

static void iso_basename(const char* in, char* out, size_t outlen) {
	/* strip device prefix like (cd0) and leading slashes */
	const char* p = in;
	if(*p == '(') {
		const char* q = strchr(p, ')');
		if(q != NULL)
			p = q + 1;
	}
	if(*p == '/')
		p++;
	size_t len = strlen(p);
	if(len + 2 > outlen)
		len = outlen - 2;
	out[0] = '/';
	memcpy(out + 1, p, len);
	out[len + 1] = '\0';
}

/* Whitespace-aware helpers for the tiny config scanner below: grub
 * separates keywords and arguments with spaces or tabs. */
static const char* cfg_skip_ws(const char* p) {
	while(*p == ' ' || *p == '\t')
		p++;
	return p;
}

static int cfg_kw(const char* s, const char* kw) {
	size_t n = strlen(kw);
	if(strncmp(s, kw, n) != 0)
		return 0;
	char c = s[n];
	return c == '\0' || c == ' ' || c == '\t' || c == '\r';
}

/* Copies the next whitespace-delimited token (without the trailing CR)
 * and advances *pp past it. */
static void cfg_token(const char** pp, char* out, size_t outlen) {
	const char* p = cfg_skip_ws(*pp);
	size_t len = 0;
	while(*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' &&
			*p != '\n') {
		if(len + 1 < outlen)
			out[len++] = *p;
		p++;
	}
	out[len] = '\0';
	if(*p == '\r')
		p++;
	*pp = p;
}

/* Very small grub/isolinux config scanner for kernel+initrd paths. */
static void iso_probe_config(ewvm_disk_t* d, ewvm_boot_info_t* info) {
	static const char* cfg_paths[] = {
		"/boot/grub/grub.cfg",
		"/boot/grub2/grub.cfg",
		"/isolinux/isolinux.cfg",
		"/syslinux/syslinux.cfg",
		"/boot/isolinux/isolinux.cfg",
		"/boot/syslinux/syslinux.cfg",
	};
	char* text = (char*)malloc(32768);
	if(text == NULL)
		return;
	for(size_t i = 0; i < sizeof(cfg_paths) / sizeof(cfg_paths[0]); i++) {
		if(iso_read_text(d, cfg_paths[i], text, 32768) != 0)
			continue;
		char* line = text;
		while(*line != '\0' && !info->found) {
			char* nl = strchr(line, '\n');
			if(nl != NULL)
				*nl = '\0';
			const char* p = cfg_skip_ws(line);
			if(cfg_kw(p, "linux") || cfg_kw(p, "linuxefi")) {
				const char* q = p;
				while(*q != '\0' && *q != ' ' && *q != '\t')
					q++;
				char kernel[256];
				cfg_token(&q, kernel, sizeof(kernel));
				if(kernel[0] != '\0') {
					q = cfg_skip_ws(q);
					snprintf(info->cmdline, sizeof(info->cmdline), "%s", q);
					char* cr = strchr(info->cmdline, '\r');
					if(cr != NULL)
						*cr = '\0';
					iso_basename(kernel, info->kernel,
							sizeof(info->kernel));
					if(disk_iso_find(d, info->kernel, NULL, NULL) == 0) {
						info->found = 1;
						/* look ahead for an initrd line */
						char* next = nl != NULL ? nl + 1 : NULL;
						while(next != NULL && *next != '\0') {
							char* nnl = strchr(next, '\n');
							if(nnl != NULL)
								*nnl = '\0';
							const char* rp = cfg_skip_ws(next);
							if(cfg_kw(rp, "initrd") ||
									cfg_kw(rp, "initrdefi")) {
								while(*rp != '\0' && *rp != ' ' &&
										*rp != '\t')
									rp++;
								char ip[256];
								cfg_token(&rp, ip, sizeof(ip));
								if(ip[0] != '\0')
									iso_basename(ip, info->initrd,
											sizeof(info->initrd));
								break;
							}
							if(nnl == NULL)
								break;
							next = nnl + 1;
						}
						break;
					}
				}
			}
			if(nl == NULL)
				break;
			line = nl + 1;
		}
		if(info->found)
			break;
	}
	free(text);
}

int disk_iso_probe_boot(ewvm_disk_t* d, ewvm_boot_info_t* info) {
	if(info == NULL)
		return -1;
	memset(info, 0, sizeof(*info));
	if(!disk_has_iso(d))
		return -1;
	static const char* kernels[] = {
		"/vmlinuz", "/vmlinuz-linux", "/Image", "/boot/vmlinuz",
		"/boot/vmlinuz-linux", "/boot/Image", "/boot/kernel.img",
		"/boot/arm64/Image", "/casper/vmlinuz", "/live/vmlinuz",
	};
	static const char* initrds[] = {
		"/initrd.img", "/initramfs-linux.img", "/initrd",
		"/boot/initrd.img", "/boot/initramfs-linux.img",
		"/boot/initrd", "/casper/initrd", "/live/initrd",
	};
	for(size_t i = 0; i < sizeof(kernels) / sizeof(kernels[0]); i++) {
		uint64_t lba = 0, size = 0;
		if(disk_iso_find(d, kernels[i], &lba, &size) == 0 && size > 0) {
			snprintf(info->kernel, sizeof(info->kernel), "%s", kernels[i]);
			info->found = 1;
			for(size_t j = 0;
					j < sizeof(initrds) / sizeof(initrds[0]); j++) {
				uint64_t ilba = 0, isize = 0;
				if(disk_iso_find(d, initrds[j], &ilba, &isize) == 0 &&
						isize > 0) {
					snprintf(info->initrd, sizeof(info->initrd),
							"%s", initrds[j]);
					break;
				}
			}
			info->cmdline[0] = '\0';
			return 0;
		}
	}
	iso_probe_config(d, info);
	return info->found ? 0 : -1;
}
