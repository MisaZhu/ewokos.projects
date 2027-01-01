/* "virt" machine: platform devices, virtio wiring, device tree and boot. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "internal.h"
#include <ewvm/fdt.h>
#include <ewvm/machine.h>
#include <ewvm/inflate.h>

/* Linux arm64 Image load address (QEMU virt compatible). */
#define KERNEL_LOAD_PA  (EWVM_RAM_BASE + 0x80000ULL)
/* Room reserved at the top of RAM for the DTB (128 KiB). */
#define DTB_RESERVE     0x20000ULL
#define LOAD_CHUNK      0x100000ULL

/* PSCI function ids (base | id) */
#define PSCI_ID_VERSION        0x0
#define PSCI_ID_CPU_SUSPEND    0x1
#define PSCI_ID_CPU_OFF        0x2
#define PSCI_ID_CPU_ON         0x3
#define PSCI_ID_AFFINITY_INFO  0x4
#define PSCI_ID_MIGRATE        0x5
#define PSCI_ID_MIGRATE_TYPE   0x6
#define PSCI_ID_SYSTEM_OFF     0x8
#define PSCI_ID_SYSTEM_RESET   0x9
#define PSCI_ID_FEATURES       0xa

#define PSCI_RET_SUCCESS        0
#define PSCI_RET_NOT_SUPPORTED  (-1)
#define PSCI_RET_INVALID_PARAMS (-2)
#define PSCI_RET_ALREADY_ON     (-4)

#define PSCI_VERSION_1_0 0x00010000u

/* ---- small helpers -------------------------------------------------- */

static uint64_t align_down(uint64_t v, uint64_t a) {
	return v & ~(a - 1);
}

/* ---- FDT property helpers ------------------------------------------- */

static void prop_regs(ewvm_fdt_t* f, const char* name,
		const uint64_t* addrs, const uint64_t* sizes, size_t n) {
	uint8_t buf[64];
	if(n > 4)
		n = 4;
	for(size_t i = 0; i < n; i++) {
		uint8_t* p = buf + i * 16;
		uint64_t a = addrs[i], s = sizes[i];
		for(int k = 0; k < 8; k++) {
			p[k] = (uint8_t)(a >> (56 - 8 * k));
			p[8 + k] = (uint8_t)(s >> (56 - 8 * k));
		}
	}
	fdt_prop(f, name, buf, n * 16);
}

static void prop_cells(ewvm_fdt_t* f, const char* name,
		const uint32_t* cells, size_t n) {
	fdt_prop_u32_array(f, name, cells, n);
}

static void prop_strlist2(ewvm_fdt_t* f, const char* name,
		const char* a, const char* b) {
	char buf[128];
	size_t la = strlen(a) + 1;
	size_t lb = strlen(b) + 1;
	if(la + lb > sizeof(buf))
		return;
	memcpy(buf, a, la);
	memcpy(buf + la, b, lb);
	fdt_prop(f, name, buf, la + lb);
}

/* ---- FDT construction ----------------------------------------------- */

static int build_fdt(ewvm_vm_t* vm, uint8_t* fdtmem, size_t cap,
		uint64_t initrd_pa, uint64_t initrd_size, const char* cmdline) {
	ewvm_fdt_t* f = (ewvm_fdt_t*)malloc(sizeof(*f));
	if(f == NULL)
		return -1;
	fdt_begin(f, fdtmem, cap);

	fdt_begin_node(f, "");

	prop_cells(f, "#address-cells", (const uint32_t[]){ 2 }, 1);
	prop_cells(f, "#size-cells", (const uint32_t[]){ 2 }, 1);
	prop_strlist2(f, "compatible", "linux,dummy-virt", "ewvm,virt");
	fdt_prop_string(f, "model", "ewvm virt");
	prop_cells(f, "interrupt-parent", (const uint32_t[]){ 1 }, 1);

	/* /chosen */
	fdt_begin_node(f, "chosen");
	fdt_prop_string(f, "bootargs", cmdline != NULL ? cmdline : "");
	fdt_prop_string(f, "stdout-path", "serial0:115200n8");
	if(initrd_size > 0) {
		fdt_prop_u64(f, "linux,initrd-start", initrd_pa);
		fdt_prop_u64(f, "linux,initrd-end", initrd_pa + initrd_size);
	}
	fdt_end_node(f);

	/* /aliases */
	fdt_begin_node(f, "aliases");
	fdt_prop_string(f, "serial0", "/pl011@9000000");
	fdt_end_node(f);

	/* /cpus */
	fdt_begin_node(f, "cpus");
	prop_cells(f, "#address-cells", (const uint32_t[]){ 1 }, 1);
	prop_cells(f, "#size-cells", (const uint32_t[]){ 0 }, 1);
	for(uint32_t i = 0; i < vm->cfg.smp; i++) {
		char name[24];
		snprintf(name, sizeof(name), "cpu@%u", i);
		fdt_begin_node(f, name);
		fdt_prop_string(f, "device_type", "cpu");
		fdt_prop_string(f, "compatible", "arm,cortex-a53");
		prop_cells(f, "reg", &i, 1);
		fdt_prop_string(f, "enable-method", "psci");
		fdt_end_node(f);
	}
	fdt_end_node(f);

	/* /memory@40000000 */
	fdt_begin_node(f, "memory@40000000");
	fdt_prop_string(f, "device_type", "memory");
	{
		uint64_t addrs[1] = { EWVM_RAM_BASE };
		uint64_t sizes[1] = { vm->ram_size };
		prop_regs(f, "reg", addrs, sizes, 1);
	}
	fdt_end_node(f);

	/* /psci */
	fdt_begin_node(f, "psci");
	fdt_prop_string(f, "compatible", "arm,psci-1.0");
	fdt_prop_string(f, "method", "hvc");
	fdt_prop_u32(f, "cpu_suspend", 0xc4000001u);
	fdt_prop_u32(f, "cpu_off", 0x84000002u);
	fdt_prop_u32(f, "cpu_on", 0xc4000003u);
	fdt_prop_u32(f, "migrate", 0xc4000005u);
	fdt_end_node(f);

	/* /interrupt-controller@8000000 (GICv2) */
	fdt_begin_node(f, "interrupt-controller@8000000");
	prop_strlist2(f, "compatible", "arm,cortex-a15-gic", "arm,gic-400");
	{
		uint64_t addrs[2] = { EWVM_GICD_BASE, EWVM_GICC_BASE };
		uint64_t sizes[2] = { 0x10000, 0x10000 };
		prop_regs(f, "reg", addrs, sizes, 2);
	}
	prop_cells(f, "#interrupt-cells", (const uint32_t[]){ 3 }, 1);
	fdt_prop_empty(f, "interrupt-controller");
	fdt_prop_u32(f, "phandle", 1);
	fdt_end_node(f);

	/* /timer */
	fdt_begin_node(f, "timer");
	fdt_prop_string(f, "compatible", "arm,armv8-timer");
	{
		static const uint32_t irqs[] = {
			1, 13, 0xf08,  /* secure EL1 physical */
			1, 14, 0xf08,  /* non-secure EL1 physical */
			1, 11, 0xf08,  /* EL1 virtual */
			1, 10, 0xf08,  /* EL2 physical */
		};
		prop_cells(f, "interrupts", irqs, sizeof(irqs) / sizeof(irqs[0]));
	}
	fdt_end_node(f);

	/* /pl011@9000000 */
	fdt_begin_node(f, "pl011@9000000");
	prop_strlist2(f, "compatible", "arm,pl011", "arm,primecell");
	{
		uint64_t addrs[1] = { EWVM_UART_BASE };
		uint64_t sizes[1] = { 0x1000 };
		prop_regs(f, "reg", addrs, sizes, 1);
	}
	prop_cells(f, "interrupts", (const uint32_t[]){ 0, 1, 4 }, 3);
	prop_cells(f, "clocks", (const uint32_t[]){ 2, 2 }, 2);
	prop_strlist2(f, "clock-names", "uartclk", "apb_pclk");
	fdt_end_node(f);

	/* /pl031@9010000 */
	fdt_begin_node(f, "pl031@9010000");
	prop_strlist2(f, "compatible", "arm,pl031", "arm,primecell");
	{
		uint64_t addrs[1] = { EWVM_RTC_BASE };
		uint64_t sizes[1] = { 0x1000 };
		prop_regs(f, "reg", addrs, sizes, 1);
	}
	prop_cells(f, "interrupts", (const uint32_t[]){ 0, 2, 4 }, 3);
	prop_cells(f, "clocks", (const uint32_t[]){ 2 }, 1);
	fdt_prop_string(f, "clock-names", "apb_pclk");
	fdt_end_node(f);

	/* fixed 24 MHz APB clock for the primecell devices */
	fdt_begin_node(f, "apb-pclk");
	fdt_prop_string(f, "compatible", "fixed-clock");
	prop_cells(f, "#clock-cells", (const uint32_t[]){ 0 }, 1);
	fdt_prop_u32(f, "clock-frequency", 24000000u);
	fdt_prop_string(f, "clock-output-names", "apb_pclk");
	fdt_prop_u32(f, "phandle", 2);
	fdt_end_node(f);

	/* virtio-mmio transports */
	for(int i = 0; i < vm->nvirtio; i++) {
		ewvm_virtio_dev_t* d = vm->virtio_devs[i];
		if(d == NULL)
			continue;
		char name[40];
		snprintf(name, sizeof(name), "virtio_mmio@%llx",
				(unsigned long long)d->base);
		fdt_begin_node(f, name);
		fdt_prop_string(f, "compatible", "virtio,mmio");
		{
			uint64_t addrs[1] = { d->base };
			uint64_t sizes[1] = { EWVM_VIRTIO_STRIDE };
			prop_regs(f, "reg", addrs, sizes, 1);
		}
		uint32_t spi = d->irq >= 32 ? d->irq - 32 : 0;
		uint32_t irq[3] = { 0, spi, 4 };
		prop_cells(f, "interrupts", irq, 3);
		fdt_prop_empty(f, "dma-coherent");
		fdt_end_node(f);
	}

	fdt_end_node(f); /* root */

	size_t total = fdt_finish(f, 0);
	free(f);
	return total > 0 ? (int)total : -1;
}

/* ---- boot image loading --------------------------------------------- */

static int host_file_open(const char* path, int* fd_out, uint64_t* size) {
	int fd = open(path, O_RDONLY);
	if(fd < 0)
		return -1;
	struct stat st;
	if(fstat(fd, &st) != 0) {
		close(fd);
		return -1;
	}
	*fd_out = fd;
	*size = (uint64_t)st.st_size;
	return 0;
}

static uint8_t* ram_ptr(ewvm_vm_t* vm, uint64_t pa, uint64_t size) {
	if(vm->ram == NULL || pa < vm->ram_base)
		return NULL;
	uint64_t off = pa - vm->ram_base;
	if(off > vm->ram_size || size > vm->ram_size - off)
		return NULL;
	return vm->ram + off;
}

static int read_fd_into_ram(ewvm_vm_t* vm, int fd, uint64_t pa,
		uint64_t size) {
	uint8_t* dst = ram_ptr(vm, pa, size);
	if(dst == NULL)
		return -1;
	uint64_t done = 0;
	while(done < size) {
		uint32_t chunk = (uint32_t)(size - done);
		if(chunk > LOAD_CHUNK)
			chunk = LOAD_CHUNK;
		ssize_t n = pread(fd, dst + done, chunk, (off_t)done);
		if(n < 0) {
			if(errno == EINTR)
				continue;
			return -1;
		}
		if(n == 0) {
			memset(dst + done, 0, (size_t)(size - done));
			break;
		}
		done += (uint64_t)n;
	}
	return 0;
}

static ewvm_disk_t* iso_lookup(ewvm_vm_t* vm, const char* path,
		uint64_t* lba, uint64_t* size) {
	for(int i = 0; i < vm->ndisks; i++) {
		ewvm_disk_t* d = vm->disks[i];
		if(d == NULL)
			continue;
		if(disk_iso_find(d, path, lba, size) == 0)
			return d;
	}
	return NULL;
}

static int read_iso_into_ram(ewvm_vm_t* vm, ewvm_disk_t* d, uint64_t lba,
		uint64_t pa, uint64_t size) {
	uint8_t* dst = ram_ptr(vm, pa, size);
	if(dst == NULL)
		return -1;
	uint64_t off = lba * 2048ULL;
	uint64_t done = 0;
	while(done < size) {
		uint32_t chunk = (uint32_t)(size - done);
		if(chunk > LOAD_CHUNK)
			chunk = LOAD_CHUNK;
		if(disk_pread(d, off + done, dst + done, chunk) != 0)
			return -1;
		done += chunk;
	}
	return 0;
}

/* Resolves a kernel/initrd source: absolute host path first, then a path
 * inside one of the attached ISO9660 images.  Returns 0 and fills the
 * descriptor on success. */
typedef struct {
	int         from_iso;
	int         host_fd;
	ewvm_disk_t* iso_disk;
	uint64_t    iso_lba;
	uint64_t    size;
	char        desc[192];
} load_src_t;

static int resolve_source(ewvm_vm_t* vm, const char* path, load_src_t* out) {
	memset(out, 0, sizeof(*out));
	out->host_fd = -1;
	if(path == NULL || path[0] == '\0')
		return -1;
	if(host_file_open(path, &out->host_fd, &out->size) == 0) {
		snprintf(out->desc, sizeof(out->desc), "%s", path);
		return 0;
	}
	if(path[0] == '/') {
		uint64_t lba = 0, size = 0;
		ewvm_disk_t* d = iso_lookup(vm, path, &lba, &size);
		if(d != NULL) {
			out->from_iso = 1;
			out->iso_disk = d;
			out->iso_lba = lba;
			out->size = size;
			snprintf(out->desc, sizeof(out->desc), "iso:%s", path);
			return 0;
		}
	}
	return -1;
}

static void release_source(load_src_t* s) {
	if(s->host_fd >= 0) {
		close(s->host_fd);
		s->host_fd = -1;
	}
}

static int load_source_to_ram(ewvm_vm_t* vm, load_src_t* s, uint64_t pa) {
	if(s->from_iso)
		return read_iso_into_ram(vm, s->iso_disk, s->iso_lba, pa, s->size);
	return read_fd_into_ram(vm, s->host_fd, pa, s->size);
}

static uint32_t rd_le32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_source_buf(load_src_t* s, uint8_t** out, uint64_t* outlen) {
	if(s->size == 0 || s->size > 512ULL * 1024 * 1024)
		return -1;
	uint8_t* buf = (uint8_t*)malloc((size_t)s->size);
	if(buf == NULL)
		return -1;
	uint64_t done = 0;
	if(s->from_iso) {
		uint64_t off = s->iso_lba * 2048ULL;
		while(done < s->size) {
			uint32_t chunk = (uint32_t)(s->size - done);
			if(chunk > LOAD_CHUNK)
				chunk = LOAD_CHUNK;
			if(disk_pread(s->iso_disk, off + done, buf + done,
					chunk) != 0) {
				free(buf);
				return -1;
			}
			done += chunk;
		}
	} else {
		while(done < s->size) {
			uint32_t chunk = (uint32_t)(s->size - done);
			if(chunk > LOAD_CHUNK)
				chunk = LOAD_CHUNK;
			ssize_t n = pread(s->host_fd, buf + done, chunk,
					(off_t)done);
			if(n < 0) {
				if(errno == EINTR)
					continue;
				free(buf);
				return -1;
			}
			if(n == 0) {
				memset(buf + done, 0,
						(size_t)(s->size - done));
				break;
			}
			done += (uint64_t)n;
		}
	}
	*out = buf;
	*outlen = s->size;
	return 0;
}

/* Reads a kernel source and returns a raw arm64 Image.  Handles plain
 * Images, raw gzip Image.gz and EFI zboot (MZ/zimg header wrapping a gzip
 * payload), rejecting anything that is not an arm64 Image up front so a
 * wrong-arch ISO fails with a clear error instead of running garbage. */
static int prepare_kernel_image(ewvm_vm_t* vm, load_src_t* ksrc,
		uint8_t** img, uint64_t* img_size, char* err, size_t errlen) {
	uint8_t* buf = NULL;
	uint64_t size = 0;
	if(read_source_buf(ksrc, &buf, &size) != 0) {
		snprintf(err, errlen, "failed to load kernel '%s'", ksrc->desc);
		return -1;
	}
	uint8_t* out = buf;
	uint64_t out_size = size;

	if(size >= 0x40 && buf[0] == 'M' && buf[1] == 'Z' &&
			memcmp(buf + 4, "zimg", 4) == 0) {
		uint32_t poff = rd_le32(buf + 8);
		uint32_t psize = rd_le32(buf + 12);
		char ctype[9];
		memcpy(ctype, buf + 0x18, 8);
		ctype[8] = '\0';
		if(strcmp(ctype, "gzip") != 0) {
			snprintf(err, errlen,
				"unsupported EFI zboot compression '%s' in kernel '%s'",
				ctype, ksrc->desc);
			free(buf);
			return -1;
		}
		if((uint64_t)poff > size || (uint64_t)psize > size - poff) {
			snprintf(err, errlen, "corrupt EFI zboot kernel '%s'",
					ksrc->desc);
			free(buf);
			return -1;
		}
		uint8_t* dec = NULL;
		uint64_t declen = 0;
		if(ewvm_gunzip(buf + poff, psize, &dec, &declen) != 0) {
			snprintf(err, errlen,
				"failed to decompress EFI zboot kernel '%s'",
				ksrc->desc);
			free(buf);
			return -1;
		}
		vm_log(vm, "machine: decompressed zboot kernel %s (%llu -> %llu bytes)",
			ksrc->desc, (unsigned long long)psize,
			(unsigned long long)declen);
		free(buf);
		out = dec;
		out_size = declen;
	} else if(size >= 2 && buf[0] == 0x1f && buf[1] == 0x8b) {
		uint8_t* dec = NULL;
		uint64_t declen = 0;
		if(ewvm_gunzip(buf, (size_t)size, &dec, &declen) != 0) {
			snprintf(err, errlen, "failed to decompress kernel '%s'",
					ksrc->desc);
			free(buf);
			return -1;
		}
		vm_log(vm, "machine: decompressed gzip kernel %s (%llu -> %llu bytes)",
			ksrc->desc, (unsigned long long)size,
			(unsigned long long)declen);
		free(buf);
		out = dec;
		out_size = declen;
	}
	/* Linux arm64 Image magic at offset 56 ("ARM\x64"). */
	if(out_size < 64 || memcmp(out + 56, "ARM\x64", 4) != 0) {
		snprintf(err, errlen,
			"kernel '%s' is not an arm64 Linux Image (wrong architecture or unsupported format)",
			ksrc->desc);
		free(out);
		return -1;
	}
	*img = out;
	*img_size = out_size;
	return 0;
}

static int boot_from_sources(ewvm_vm_t* vm, load_src_t* ksrc,
		load_src_t* isrc, const char* cmdline, char* err, size_t errlen) {
	uint64_t ram_end = vm->ram_base + vm->ram_size;
	if(vm->ram_size < 32ULL * 1024 * 1024) {
		snprintf(err, errlen, "guest RAM too small (need >= 32 MiB)");
		return -1;
	}
	uint64_t dtb_pa = align_down(ram_end - DTB_RESERVE, 0x1000);
	uint64_t initrd_pa = 0, initrd_size = 0;
	if(isrc != NULL) {
		initrd_size = isrc->size;
		if(initrd_size == 0) {
			isrc = NULL;
		} else {
			initrd_pa = align_down(dtb_pa - initrd_size, 0x1000);
			if(initrd_pa <= KERNEL_LOAD_PA ||
					dtb_pa - initrd_pa < initrd_size) {
				snprintf(err, errlen,
					"initrd (%llu bytes) is too large for %llu bytes of guest RAM",
					(unsigned long long)initrd_size,
					(unsigned long long)vm->ram_size);
				return -1;
			}
		}
	}
	uint64_t kernel_limit = initrd_size > 0 ? initrd_pa : dtb_pa;
	uint8_t* kimg = NULL;
	uint64_t ksize = 0;
	if(prepare_kernel_image(vm, ksrc, &kimg, &ksize, err, errlen) != 0)
		return -1;
	if(KERNEL_LOAD_PA + ksize > kernel_limit) {
		snprintf(err, errlen,
			"kernel (%llu bytes) does not fit in guest RAM",
			(unsigned long long)ksize);
		free(kimg);
		return -1;
	}
	vm_log(vm, "machine: loading kernel %s (%llu bytes) at 0x%llx",
		ksrc->desc, (unsigned long long)ksize,
		(unsigned long long)KERNEL_LOAD_PA);
	uint8_t* kdst = ram_ptr(vm, KERNEL_LOAD_PA, ksize);
	if(kdst == NULL) {
		snprintf(err, errlen, "failed to load kernel '%s'", ksrc->desc);
		free(kimg);
		return -1;
	}
	memcpy(kdst, kimg, (size_t)ksize);
	free(kimg);
	if(initrd_size > 0) {
		vm_log(vm, "machine: loading initrd %s (%llu bytes) at 0x%llx",
			isrc->desc, (unsigned long long)initrd_size,
			(unsigned long long)initrd_pa);
		if(load_source_to_ram(vm, isrc, initrd_pa) != 0) {
			snprintf(err, errlen, "failed to load initrd '%s'",
					isrc->desc);
			return -1;
		}
	}
	uint8_t* dtb_mem = ram_ptr(vm, dtb_pa, DTB_RESERVE);
	if(dtb_mem == NULL) {
		snprintf(err, errlen, "cannot place device tree in RAM");
		return -1;
	}
	int fdt_size = build_fdt(vm, dtb_mem, DTB_RESERVE, initrd_pa,
			initrd_size, cmdline);
	if(fdt_size <= 0) {
		snprintf(err, errlen, "device tree generation failed");
		return -1;
	}
	vm->dtb_buf = dtb_mem;
	vm->dtb_pa = dtb_pa;
	vm->dtb_size = (uint64_t)fdt_size;
	vm->initrd_pa = initrd_pa;
	vm->initrd_size = initrd_size;
	vm->boot_pc = KERNEL_LOAD_PA;
	vm->boot_pstate = 0x3c5u;   /* EL1h, DAIF masked */
	vm->guest_loaded = 1;
	vm_log(vm, "machine: kernel boot, dtb at 0x%llx (%u bytes), cmdline: %s",
		(unsigned long long)dtb_pa, (unsigned)fdt_size,
		cmdline != NULL ? cmdline : "");
	return 0;
}

/* ---- built-in self-test guest --------------------------------------- */

/* Code + data (little-endian words, assembled from the sequence below).
 * Loaded at KERNEL_LOAD_PA; writes a banner to the PL011 and asks PSCI
 * for SYSTEM_OFF so the frontend terminates cleanly. */
static const uint32_t selftest_code[] = {
	/* 0x00 */ 0x58000301u, /* ldr  x1, [pc, #0x60]  ; PL011 base */
	/* 0x04 */ 0x10000102u, /* adr  x2, +0x24        ; message */
	/* 0x08 */ 0x38401440u, /* ldrb w0, [x2], #1 */
	/* 0x0c */ 0x34000060u, /* cbz  w0, +0xc         ; -> 0x18 */
	/* 0x10 */ 0x39000020u, /* strb w0, [x1] */
	/* 0x14 */ 0x17fffffdu, /* b    -0xc             ; -> 0x08 */
	/* 0x18 */ 0x58000280u, /* ldr  x0, [pc, #0x50]  ; PSCI SYSTEM_OFF */
	/* 0x1c */ 0xd4000002u, /* hvc  #0 */
	/* 0x20 */ 0x14000000u, /* b    . */
	/* 0x24 */ 0x77650a0du, /* "\r\new" */
	0x73206d76u, 0x74666c65u, 0x3a747365u, 0x72616120u,
	0x34366863u, 0x65756720u, 0x61207473u, 0x6576696cu,
	0x53502820u, 0x53204943u, 0x45545359u, 0x464f5f4du,
	0x0a0d2946u, /* "\r\n\0" */
	0x00000000u,
	/* 0x60 */ 0x09000000u, 0x00000000u, /* literal: PL011 */
	/* 0x68 */ 0x84000008u, 0x00000000u, /* literal: PSCI SYSTEM_OFF */
};

int machine_load_selftest(ewvm_vm_t* vm) {
	uint32_t bytes = (uint32_t)sizeof(selftest_code);
	uint8_t* dst = ram_ptr(vm, KERNEL_LOAD_PA, bytes);
	if(dst == NULL)
		return -1;
	memcpy(dst, selftest_code, bytes);
	vm->dtb_buf = NULL;
	vm->dtb_pa = 0;
	vm->dtb_size = 0;
	vm->initrd_pa = 0;
	vm->initrd_size = 0;
	vm->boot_pc = KERNEL_LOAD_PA;
	vm->boot_pstate = 0x3c5u;
	vm->guest_loaded = 1;
	return 0;
}

int machine_has_guest(const ewvm_vm_t* vm) {
	return vm != NULL && vm->guest_loaded;
}

/* ---- PSCI ------------------------------------------------------------ */

static void machine_reset_state(ewvm_vm_t* vm) {
	if(vm->gic != NULL)
		gic_reset(vm->gic);
	if(vm->uart != NULL)
		uart_reset(vm->uart);
	if(vm->rtc != NULL)
		rtc_reset(vm->rtc);
	cpu_reset(&vm->cpu, vm->boot_pstate, vm->boot_pc,
			vm->dtb_size > 0 ? vm->dtb_pa : 0);
}

static int64_t psci_features(uint64_t fn) {
	uint64_t base = fn & ~0x1fULL;
	uint64_t id = fn & 0x1fULL;
	if(base != 0x84000000ULL && base != 0xc4000000ULL)
		return PSCI_RET_NOT_SUPPORTED;
	switch(id) {
		case PSCI_ID_VERSION:
		case PSCI_ID_CPU_SUSPEND:
		case PSCI_ID_CPU_OFF:
		case PSCI_ID_CPU_ON:
		case PSCI_ID_AFFINITY_INFO:
		case PSCI_ID_SYSTEM_OFF:
		case PSCI_ID_SYSTEM_RESET:
		case PSCI_ID_FEATURES:
			return PSCI_RET_SUCCESS;
	}
	return PSCI_RET_NOT_SUPPORTED;
}

int64_t machine_psci(ewvm_vm_t* vm, uint64_t fn, uint64_t a1, uint64_t a2,
		uint64_t a3, uint64_t a4) {
	(void)a4;
	if(vm == NULL)
		return PSCI_RET_NOT_SUPPORTED;
	uint64_t base = fn & ~0x1fULL;
	if(base != 0x84000000ULL && base != 0xc4000000ULL)
		return PSCI_RET_NOT_SUPPORTED;
	uint64_t id = fn & 0x1fULL;
	switch(id) {
		case PSCI_ID_VERSION:
			return (int64_t)PSCI_VERSION_1_0;
		case PSCI_ID_CPU_SUSPEND:
			/* No retention states; treat as a shallow power state. */
			return PSCI_RET_SUCCESS;
		case PSCI_ID_CPU_OFF:
			vm->cpu.halted = 1;
			vm_request_stop(vm, 0);
			return PSCI_RET_SUCCESS;
		case PSCI_ID_CPU_ON: {
			uint64_t target = a1;
			if(target == 0 || target == vm->cpu.mpidr_el1 ||
					target == (vm->cpu.mpidr_el1 & 0xff00ffffffULL))
				return PSCI_RET_ALREADY_ON;
			return PSCI_RET_INVALID_PARAMS;
		}
		case PSCI_ID_AFFINITY_INFO: {
			uint64_t target = a1;
			if(target == 0 || target == vm->cpu.mpidr_el1 ||
					target == (vm->cpu.mpidr_el1 & 0xff00ffffffULL))
				return 0; /* ON */
			return PSCI_RET_INVALID_PARAMS;
		}
		case PSCI_ID_MIGRATE:
			return PSCI_RET_NOT_SUPPORTED;
		case PSCI_ID_MIGRATE_TYPE:
			return 2; /* migration not required (uniprocessor) */
		case PSCI_ID_SYSTEM_OFF:
			vm->cpu.poweroff = 1;
			vm->cpu.wfi = 0;
			vm_request_stop(vm, 0);
			return PSCI_RET_SUCCESS;
		case PSCI_ID_SYSTEM_RESET:
			machine_reset_state(vm);
			return PSCI_RET_SUCCESS;
		case PSCI_ID_FEATURES:
			return psci_features(a1);
		case 0x7: /* MIGRATE_INFO_UP_CPU */
			return PSCI_RET_NOT_SUPPORTED;
	}
	/* system_reset2 (0x12) and everything else */
	(void)a2;
	(void)a3;
	return PSCI_RET_NOT_SUPPORTED;
}

/* ---- board init ------------------------------------------------------ */

static int add_virtio_blk(ewvm_vm_t* vm, int idx, char* err,
		size_t errlen) {
	uint32_t irq = EWVM_VIRTIO_IRQ_BASE + (uint32_t)vm->nvirtio;
	uint64_t base = EWVM_VIRTIO_BASE +
		(uint64_t)vm->nvirtio * EWVM_VIRTIO_STRIDE;
	ewvm_virtio_dev_t* dev = virtio_blk_create(vm, base, irq,
			vm->disks[idx]);
	if(dev == NULL) {
		snprintf(err, errlen, "failed to create virtio-blk device");
		return -1;
	}
	vm->blk[idx] = dev;
	return 0;
}

static int add_virtio_simple(ewvm_vm_t* vm, int kind, char* err,
		size_t errlen) {
	uint32_t irq = EWVM_VIRTIO_IRQ_BASE + (uint32_t)vm->nvirtio;
	uint64_t base = EWVM_VIRTIO_BASE +
		(uint64_t)vm->nvirtio * EWVM_VIRTIO_STRIDE;
	ewvm_virtio_dev_t* dev = NULL;
	switch(kind) {
		case 0:
			dev = virtio_net_create(vm, base, irq, 1);
			vm->net = dev;
			break;
		case 1:
			dev = virtio_gpu_create(vm, base, irq,
					vm->cfg.gpu_width, vm->cfg.gpu_height);
			vm->gpu = dev;
			break;
		case 2:
			dev = virtio_input_create(vm, base, irq, 0);
			vm->kbd = dev;
			break;
		case 3:
			dev = virtio_input_create(vm, base, irq, 1);
			vm->mouse = dev;
			break;
		case 4:
			dev = virtio_rng_create(vm, base, irq);
			vm->rng = dev;
			break;
	}
	if(dev == NULL) {
		snprintf(err, errlen, "failed to create virtio device");
		return -1;
	}
	return 0;
}

int machine_init(ewvm_vm_t* vm, char* err, size_t errlen) {
	if(gic_create(vm) == NULL) {
		snprintf(err, errlen, "failed to create GIC");
		return -1;
	}
	if(uart_create(vm) == NULL) {
		snprintf(err, errlen, "failed to create UART");
		return -1;
	}
	if(rtc_create(vm) == NULL) {
		snprintf(err, errlen, "failed to create RTC");
		return -1;
	}

	/* Block devices: open backing files and attach virtio-blk. */
	for(int i = 0; i < vm->cfg.ndisks && i < EWVM_MAX_DISKS; i++) {
		ewvm_disk_t* d = NULL;
		if(disk_open(&d, &vm->cfg.disks[i], err, errlen) != 0)
			return -1;
		vm->disks[vm->ndisks] = d;
		if(add_virtio_blk(vm, vm->ndisks, err, errlen) != 0) {
			vm->ndisks++;
			return -1;
		}
		vm->ndisks++;
		vm_log(vm, "machine: disk %d '%s' %llu bytes%s%s",
			i, vm->cfg.disks[i].path,
			(unsigned long long)disk_size(d),
			disk_is_read_only(d) ? " (ro)" : "",
			disk_has_iso(d) ? " [iso9660]" : "");
	}

	/* Optional virtio devices. */
	if(vm->cfg.net_mode == EWVM_NET_NAT) {
		if(add_virtio_simple(vm, 0, err, errlen) != 0)
			return -1;
	}
	if(vm->cfg.gpu_enabled) {
		if(add_virtio_simple(vm, 1, err, errlen) != 0)
			return -1;
	}
	if(vm->cfg.input_enabled) {
		if(add_virtio_simple(vm, 2, err, errlen) != 0)
			return -1;
		if(add_virtio_simple(vm, 3, err, errlen) != 0)
			return -1;
	}
	if(add_virtio_simple(vm, 4, err, errlen) != 0)
		return -1;

	/* Boot payload: explicit kernel, or probe ISO9660 images. */
	load_src_t ksrc, isrc;
	int have_isrc = 0;
	memset(&ksrc, 0, sizeof(ksrc));
	memset(&isrc, 0, sizeof(isrc));
	ksrc.host_fd = -1;
	isrc.host_fd = -1;

	char cmdline[512];
	cmdline[0] = '\0';
	int have_kernel = 0;

	if(vm->cfg.kernel[0] != '\0') {
		if(resolve_source(vm, vm->cfg.kernel, &ksrc) != 0) {
			snprintf(err, errlen, "cannot find kernel '%s'",
					vm->cfg.kernel);
			return -1;
		}
		have_kernel = 1;
		if(vm->cfg.initrd[0] != '\0') {
			if(resolve_source(vm, vm->cfg.initrd, &isrc) != 0) {
				release_source(&ksrc);
				snprintf(err, errlen, "cannot find initrd '%s'",
						vm->cfg.initrd);
				return -1;
			}
			have_isrc = 1;
		}
		if(vm->cfg.cmdline[0] != '\0')
			snprintf(cmdline, sizeof(cmdline), "%s",
					vm->cfg.cmdline);
	} else if(vm->cfg.boot_order != 'd') {
		/* Look for a bootable ISO on the attached disks. */
		for(int i = 0; i < vm->ndisks && !have_kernel; i++) {
			ewvm_disk_t* d = vm->disks[i];
			if(d == NULL || !disk_has_iso(d))
				continue;
			ewvm_boot_info_t info;
			if(disk_iso_probe_boot(d, &info) != 0 || !info.found)
				continue;
			uint64_t lba = 0, size = 0;
			if(disk_iso_find(d, info.kernel, &lba, &size) != 0 ||
					size == 0)
				continue;
			ksrc.from_iso = 1;
			ksrc.iso_disk = d;
			ksrc.iso_lba = lba;
			ksrc.size = size;
			snprintf(ksrc.desc, sizeof(ksrc.desc), "iso:%s",
					info.kernel);
			have_kernel = 1;
			if(info.initrd[0] != '\0') {
				uint64_t ilba = 0, isize = 0;
				if(disk_iso_find(d, info.initrd, &ilba,
						&isize) == 0 && isize > 0) {
					isrc.from_iso = 1;
					isrc.iso_disk = d;
					isrc.iso_lba = ilba;
					isrc.size = isize;
					snprintf(isrc.desc, sizeof(isrc.desc),
						"iso:%s", info.initrd);
					have_isrc = 1;
				}
			}
			if(vm->cfg.cmdline[0] != '\0')
				snprintf(cmdline, sizeof(cmdline), "%s",
						vm->cfg.cmdline);
			else
				snprintf(cmdline, sizeof(cmdline), "%s",
						info.cmdline);
		}
	}

	int ret = 0;
	if(have_kernel) {
		/* Common defaults when the user gave no explicit cmdline. */
		if(cmdline[0] == '\0')
			snprintf(cmdline, sizeof(cmdline),
				"console=ttyAMA0 earlycon=pl011,0x09000000");
		else {
			/* PL011 is the only console the guest can reach: make sure
			   a config-provided cmdline still logs to it early. */
			size_t cl = strlen(cmdline);
			if(strstr(cmdline, "console=") == NULL &&
					cl + 19 < sizeof(cmdline)) {
				snprintf(cmdline + cl, sizeof(cmdline) - cl,
						" console=ttyAMA0");
				cl = strlen(cmdline);
			}
			if(strstr(cmdline, "earlycon") == NULL &&
					cl + 31 < sizeof(cmdline))
				snprintf(cmdline + cl, sizeof(cmdline) - cl,
						" earlycon=pl011,0x09000000");
		}
		/* OpenRC's modloop service sha1-hashes the whole modloop-lts
		 * (hundreds of MB) through generic C code when the guest sees
		 * no ARMv8 crypto extensions; under interpretation that single
		 * signature check takes tens of seconds. Skip it for ISO boots
		 * unless the user asked for a specific policy. */
		if(ksrc.from_iso && strstr(cmdline, "modloop_verify=") == NULL) {
			size_t cl = strlen(cmdline);
			if(cl + 19 < sizeof(cmdline))
				snprintf(cmdline + cl, sizeof(cmdline) - cl,
						" modloop_verify=no");
		}
		ret = boot_from_sources(vm, &ksrc,
				have_isrc ? &isrc : NULL, cmdline, err, errlen);
		release_source(&ksrc);
		release_source(&isrc);
	} else if(vm->cfg.kernel[0] == '\0' && vm->cfg.ndisks == 0) {
		/* Demo mode: no disk/kernel configured, run the self-test. */
		vm_log(vm, "machine: no boot image given, running built-in self-test");
		if(machine_load_selftest(vm) != 0) {
			snprintf(err, errlen, "failed to load self-test");
			return -1;
		}
	} else {
		snprintf(err, errlen,
			"no bootable kernel found: pass --kernel/--initrd or a bootable .iso (--cdrom)");
		return -1;
	}
	return ret;
}
