/* ewvm core: configuration, VM lifecycle and host input plumbing. */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "internal.h"
#include <ewvm/machine.h>

/* ---- logging --------------------------------------------------------- */

static void vm_vlog(const char* tag, const char* fmt, va_list ap) {
	char buf[512];
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	if(n < 0)
		return;
	if((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	fprintf(stderr, "[%s] %s\n", tag, buf);
}

void vm_log(ewvm_vm_t* vm, const char* fmt, ...) {
	if(vm != NULL && !vm->verbose)
		return;
	va_list ap;
	va_start(ap, fmt);
	vm_vlog("ewvm", fmt, ap);
	va_end(ap);
}

void vm_error(ewvm_vm_t* vm, const char* fmt, ...) {
	(void)vm;
	va_list ap;
	va_start(ap, fmt);
	vm_vlog("ewvm err", fmt, ap);
	va_end(ap);
}

/* ---- interrupt / stop plumbing -------------------------------------- */

void vm_raise_irq(ewvm_vm_t* vm, uint32_t intid) {
	if(vm != NULL && vm->gic != NULL)
		gic_raise(vm->gic, intid);
}

void vm_lower_irq(ewvm_vm_t* vm, uint32_t intid) {
	if(vm != NULL && vm->gic != NULL)
		gic_lower(vm->gic, intid);
}

void vm_request_stop(ewvm_vm_t* vm, int code) {
	if(vm == NULL)
		return;
	vm->stop_requested = 1;
	vm->exit_code = code;
	vm->running = 0;
}

/* ---- configuration --------------------------------------------------- */

void ewvm_config_default(ewvm_config_t* cfg) {
	if(cfg == NULL)
		return;
	memset(cfg, 0, sizeof(*cfg));
	cfg->mem_size = EWVM_RAM_SIZE_DEFAULT;
	cfg->smp = 1;
	cfg->boot_order = 0;
	cfg->net_mode = EWVM_NET_NAT;
	cfg->gpu_width = 800;
	cfg->gpu_height = 600;
	cfg->gpu_enabled = 1;
	cfg->input_enabled = 1;
	cfg->display_mode = EWVM_DISPLAY_X;
	cfg->verbose = 0;
}

void ewvm_config_usage(void) {
	fprintf(stderr,
		"ewvm %s - AArch64 virtual machine for EwokOS\n"
		"usage: ewvm [options] [disk.img ...]\n"
		"  --kernel PATH       Linux Image (host file or /path inside an ISO)\n"
		"  --initrd PATH       initramfs / initrd\n"
		"  --append CMDLINE    kernel command line\n"
		"  --cdrom FILE.iso    attach an ISO9660 image (read-only, bootable)\n"
		"  --disk FILE         attach a raw disk image\n"
		"  --disk-size SIZE    size used with --create (e.g. 2G, default 512M)\n"
		"  --create            create the backing file of --disk if missing\n"
		"  --mem SIZE          guest RAM (e.g. 256M, 512M; default 256M)\n"
		"  --net none|nat      virtio-net mode (default nat)\n"
		"  --gpu WxH           virtio-gpu scanout size (default 800x600)\n"
		"  --nogpu             disable virtio-gpu\n"
		"  --noinput           disable virtio keyboard/mouse\n"
		"  --serial FILE       write guest serial output to FILE\n"
		"  --headless          no window (serial console only)\n"
		"  --verbose           log machine setup\n"
		"  --help              show this help\n",
		EWVM_VERSION_STRING);
}

/* ---- lifecycle ------------------------------------------------------- */

ewvm_vm_t* ewvm_create(const ewvm_config_t* cfg, const ewvm_host_t* host,
		char* err, size_t errlen) {
	if(err != NULL && errlen > 0)
		err[0] = '\0';
	if(cfg == NULL) {
		if(err != NULL)
			snprintf(err, errlen, "missing configuration");
		return NULL;
	}
	uint64_t mem = cfg->mem_size;
	if(mem == 0)
		mem = EWVM_RAM_SIZE_DEFAULT;
	if(mem < 32ULL * 1024 * 1024) {
		if(err != NULL)
			snprintf(err, errlen, "guest RAM must be at least 32 MiB");
		return NULL;
	}
	if(mem > EWVM_RAM_SIZE_MAX) {
		if(err != NULL)
			snprintf(err, errlen, "guest RAM must not exceed %llu MiB",
				(unsigned long long)(EWVM_RAM_SIZE_MAX / (1024 * 1024)));
		return NULL;
	}
	/* Keep RAM a multiple of 2 MiB (Linux boot requirement). */
	mem &= ~(2ULL * 1024 * 1024 - 1);
	if(cfg->smp > 1) {
		if(err != NULL)
			snprintf(err, errlen, "only a single vCPU (smp=1) is supported");
		return NULL;
	}

	ewvm_vm_t* vm = (ewvm_vm_t*)calloc(1, sizeof(*vm));
	if(vm == NULL) {
		if(err != NULL)
			snprintf(err, errlen, "out of memory");
		return NULL;
	}
	vm->cfg = *cfg;
	vm->cfg.mem_size = mem;
	if(vm->cfg.smp == 0)
		vm->cfg.smp = 1;
	if(host != NULL)
		vm->host = *host;
	vm->verbose = cfg->verbose;

	vm->ram = (uint8_t*)calloc(1, (size_t)mem);
	if(vm->ram == NULL) {
		if(err != NULL)
			snprintf(err, errlen,
				"cannot allocate %llu MiB of guest RAM",
				(unsigned long long)(mem / (1024 * 1024)));
		free(vm);
		return NULL;
	}
	mem_setup(vm, vm->ram, mem, EWVM_RAM_BASE);
	cpu_init(vm, &vm->cpu);

	char lerr[256];
	lerr[0] = '\0';
	if(machine_init(vm, lerr, sizeof(lerr)) != 0) {
		if(err != NULL)
			snprintf(err, errlen, "%s",
				lerr[0] != '\0' ? lerr : "machine init failed");
		ewvm_destroy(vm);
		return NULL;
	}
	uint64_t x0 = vm->dtb_size > 0 ? vm->dtb_pa : 0;
	cpu_reset(&vm->cpu, vm->boot_pstate, vm->boot_pc, x0);
	vm->running = 1;
	return vm;
}

void ewvm_destroy(ewvm_vm_t* vm) {
	if(vm == NULL)
		return;
	virtio_mmio_destroy_all(vm);
	for(int i = 0; i < vm->ndisks; i++) {
		if(vm->disks[i] != NULL) {
			disk_close(vm->disks[i]);
			vm->disks[i] = NULL;
		}
	}
	vm->ndisks = 0;
	if(vm->gic != NULL) {
		gic_destroy(vm->gic);
		vm->gic = NULL;
	}
	if(vm->uart != NULL) {
		uart_destroy(vm->uart);
		vm->uart = NULL;
	}
	if(vm->rtc != NULL) {
		rtc_destroy(vm->rtc);
		vm->rtc = NULL;
	}
	free(vm->ram);
	vm->ram = NULL;
	free(vm);
}

/* ---- execution ------------------------------------------------------- */

int ewvm_step(ewvm_vm_t* vm, uint32_t max_insns) {
	if(vm == NULL || !vm->running)
		return 1;
	if(vm->net != NULL)
		virtio_net_poll((ewvm_virtio_dev_t*)vm->net);
	int r = cpu_run(&vm->cpu, max_insns);
	if(r != 0) {
		vm->running = 0;
		if(!vm->stop_requested)
			vm->exit_code = vm->cpu.fault ? 1 : 0;
	}
	return r;
}

int ewvm_running(const ewvm_vm_t* vm) {
	return vm != NULL && vm->running;
}

void ewvm_stop(ewvm_vm_t* vm) {
	if(vm != NULL)
		vm_request_stop(vm, 0);
}

int ewvm_exit_code(const ewvm_vm_t* vm) {
	return vm != NULL ? vm->exit_code : 1;
}

/* ---- host input ------------------------------------------------------ */

void ewvm_input_key(ewvm_vm_t* vm, uint32_t linux_key, int pressed) {
	if(vm == NULL || vm->kbd == NULL)
		return;
	virtio_input_push_key((ewvm_virtio_dev_t*)vm->kbd, linux_key, pressed);
}

void ewvm_serial_rx(ewvm_vm_t* vm, const char* data, uint32_t len) {
	if(vm == NULL || vm->uart == NULL || data == NULL)
		return;
	for(uint32_t i = 0; i < len; i++)
		uart_receive(vm->uart, (uint8_t)data[i]);
}

void ewvm_input_rel(ewvm_vm_t* vm, int32_t dx, int32_t dy, uint32_t buttons) {
	if(vm == NULL)
		return;
	if(vm->mouse != NULL) {
		ewvm_virtio_dev_t* m = (ewvm_virtio_dev_t*)vm->mouse;
		if(dx != 0 || dy != 0)
			virtio_input_push_rel(m, dx, dy);
		/* buttons: bit0 = left, bit1 = right, bit2 = middle */
		static const uint32_t btn_codes[3] = { 0x110, 0x111, 0x112 };
		for(int i = 0; i < 3; i++) {
			uint32_t bit = 1u << i;
			int was = (vm->mouse_buttons & bit) != 0;
			int now = (buttons & bit) != 0;
			if(was != now)
				virtio_input_push_btn(m, btn_codes[i], now);
		}
	}
	vm->mouse_buttons = buttons;
}

uint32_t ewvm_linux_key_from_ewokos(uint32_t k) {
	/* Letters: Linux evdev keycodes follow the ANSI layout (KEY_A=30,
	 * KEY_Q=16, KEY_Z=44, KEY_M=50, ...), not a contiguous alphabet. */
	if(k >= 'A' && k <= 'Z')
		k += 'a' - 'A';
	if(k >= 'a' && k <= 'z') {
		static const uint8_t letter_map[26] = {
			30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
			49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44
		};
		return letter_map[k - 'a'];
	}
	/* Digits: KEY_1(2)..KEY_9(10), KEY_0(11) */
	if(k >= '1' && k <= '9')
		return 2u + (k - '1');
	if(k == '0')
		return 11u;
	switch(k) {
		case 8:
		case 127: return 14;  /* backspace */
		case 9:   return 15;  /* tab */
		case 13:  return 28;  /* enter */
		case 27:  return 1;   /* esc */
		case ' ': return 57;  /* space */
		case 4:   return 106; /* KEY_RIGHT */
		case 5:   return 103; /* KEY_UP */
		case 19:  return 105; /* KEY_LEFT */
		case 24:  return 108; /* KEY_DOWN */
		case 0x11: return 29; /* left ctrl */
		case 0xA2: return 42; /* left shift */
		case 0xA3: return 54; /* right shift */
		case 0xF0: return 102; /* home */
		case 0xF1: return 107; /* end */
		case 0xF2: return 111; /* delete */
		case '-': return 12;
		case '=': return 13;
		case '[': return 26;
		case ']': return 27;
		case ';': return 39;
		case '\'': return 40;
		case '`': return 41;
		case '\\': return 43;
		case ',': return 51;
		case '.': return 52;
		case '/': return 53;
		case 0xA4: return 56; /* left alt (guess) */
	}
	return 0;
}
