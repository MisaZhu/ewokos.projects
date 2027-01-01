/*
 * ewvm: a full-system virtual machine for EwokOS.
 *
 * Public configuration + lifecycle API.  Guest machine model is an
 * AArch64 "virt" board (GICv2, PL011, PL031, ARM generic timer,
 * virtio-mmio) that can direct-boot a Linux Image and install from an
 * ISO9660 image on a file-backed disk.
 */
#ifndef EWVM_EWVM_H
#define EWVM_EWVM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EWVM_VERSION_STRING "0.1.0"

/* ---- virt board memory map (QEMU virt compatible, GICv2) ---------- */
#define EWVM_RAM_BASE          0x40000000ULL
#define EWVM_RAM_SIZE_DEFAULT  (256ULL * 1024 * 1024)
#define EWVM_RAM_SIZE_MAX      (512ULL * 1024 * 1024)
#define EWVM_GICD_BASE         0x08000000ULL
#define EWVM_GICC_BASE         0x08010000ULL
#define EWVM_UART_BASE         0x09000000ULL
#define EWVM_RTC_BASE          0x09010000ULL
#define EWVM_VIRTIO_BASE       0x0a000000ULL
#define EWVM_VIRTIO_STRIDE     0x200ULL
#define EWVM_VIRTIO_MAX        32
#define EWVM_UART_IRQ          33   /* SPI 1 */
#define EWVM_RTC_IRQ           34   /* SPI 2 */
#define EWVM_VIRTIO_IRQ_BASE   48   /* SPIs 16..47 */
#define EWVM_TIMER_VIRQ        27   /* PPI 3, virtual timer */
#define EWVM_TIMER_PHYS_IRQ    30   /* PPI 6, EL1 physical timer */
#define EWVM_NUM_IRQS          96

#define EWVM_MAX_DISKS         4
#define EWVM_MAX_MMIO          24

/* network modes */
#define EWVM_NET_NONE          0
#define EWVM_NET_NAT           1   /* user-mode NAT over ewokos sockets */

/* display modes */
#define EWVM_DISPLAY_NONE      0
#define EWVM_DISPLAY_X         1   /* ewokos X window (or SDL-free graph) */

typedef struct {
	char     path[256];
	int      read_only;
	int      is_iso;
	int      create;          /* create the backing file if missing */
	uint64_t create_size;     /* bytes, when create is non-zero */
} ewvm_disk_cfg_t;

typedef struct {
	uint64_t        mem_size;       /* guest RAM in bytes */
	uint32_t        smp;            /* vCPUs (1 is the only implemented value) */
	ewvm_disk_cfg_t disks[EWVM_MAX_DISKS];
	int             ndisks;
	char            kernel[256];    /* host path, or "/path/in/cdrom.iso" */
	char            initrd[256];    /* host path, or "/path/in/cdrom.iso" */
	char            cmdline[512];   /* kernel command line */
	int             boot_order;     /* 0 = auto, 'c' = cdrom, 'd' = disk */
	int             net_mode;       /* EWVM_NET_* */
	uint32_t        gpu_width;
	uint32_t        gpu_height;
	int             gpu_enabled;
	int             input_enabled;  /* virtio-input keyb/mouse from host */
	int             display_mode;   /* EWVM_DISPLAY_* */
	char            serial_path[256]; /* "" = stdout/console */
	int             verbose;
} ewvm_config_t;

/* Host services.  The VM core never calls the OS directly for these:
 * the frontend fills the table, which keeps the core host-testable and
 * lets the same VM run under the ewokos X frontend, a tty, or a test. */
typedef struct {
	void*    priv;
	uint64_t (*mono_ns)(void* priv);       /* monotonic nanoseconds */
	uint64_t (*real_ns)(void* priv);       /* wall clock nanoseconds */
	uint32_t (*random)(void* priv);
	void     (*serial_write)(void* priv, const char* buf, uint32_t len);
	/* Guest framebuffer (32-bit XRGB8888, same byte order as ewokos
	 * graph_t).  Called by virtio-gpu on RESOURCE_FLUSH of the scanout. */
	void     (*display_present)(void* priv, const uint8_t* fb,
			uint32_t w, uint32_t h);
} ewvm_host_t;

typedef struct ewvm_vm ewvm_vm_t;

void ewvm_config_default(ewvm_config_t* cfg);
void ewvm_config_usage(void);

ewvm_vm_t* ewvm_create(const ewvm_config_t* cfg, const ewvm_host_t* host,
		char* err, size_t errlen);
void ewvm_destroy(ewvm_vm_t* vm);

/* Run up to max_insns guest instructions.  Returns 0 while the VM is
 * still runnable, 1 once it has stopped/powered off. */
int  ewvm_step(ewvm_vm_t* vm, uint32_t max_insns);
int  ewvm_running(const ewvm_vm_t* vm);
void ewvm_stop(ewvm_vm_t* vm);
int  ewvm_exit_code(const ewvm_vm_t* vm);

/* Host input injection: Linux evdev key codes / relative motion. */
void ewvm_input_key(ewvm_vm_t* vm, uint32_t linux_key, int pressed);
void ewvm_input_rel(ewvm_vm_t* vm, int32_t dx, int32_t dy, uint32_t buttons);
uint32_t ewvm_linux_key_from_ewokos(uint32_t ewokos_key);

/* Host serial-console input injection: bytes enter the guest PL011 RX
 * FIFO (used by the GUI terminal view to type at a serial console). */
void ewvm_serial_rx(ewvm_vm_t* vm, const char* data, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_EWVM_H */
