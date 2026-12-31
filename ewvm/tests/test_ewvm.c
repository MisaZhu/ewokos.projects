/* Host-side unit tests for ewvm (build with the host cc, not the cross
 * toolchain).  See Makefile's "test" goal. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>

#include <ewvm/ewvm.h>
#include <ewvm/disk.h>

static int g_fail;

#define CHECK(cond, msg) do { \
	if(!(cond)) { \
		fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
		g_fail++; \
	} \
} while(0)

typedef struct {
	char   out[4096];
	size_t len;
	uint64_t ns;
	uint32_t rng;
} test_host_t;

static uint64_t t_mono(void* p) {
	return ((test_host_t*)p)->ns;
}
static uint64_t t_real(void* p) {
	(void)p;
	return 1700000000ULL * 1000000000ULL;
}
static uint32_t t_random(void* p) {
	test_host_t* h = (test_host_t*)p;
	h->rng = h->rng * 1664525u + 1013904223u;
	return h->rng;
}
static void t_serial(void* p, const char* buf, uint32_t len) {
	test_host_t* h = (test_host_t*)p;
	if(h->len + len < sizeof(h->out)) {
		memcpy(h->out + h->len, buf, len);
		h->len += len;
		h->out[h->len] = '\0';
	}
}
static void t_present(void* p, const uint8_t* fb, uint32_t w, uint32_t h) {
	(void)p; (void)fb; (void)w; (void)h;
}

static void test_selftest(void) {
	test_host_t th;
	memset(&th, 0, sizeof(th));
	th.rng = 1;
	ewvm_host_t host;
	memset(&host, 0, sizeof(host));
	host.priv = &th;
	host.mono_ns = t_mono;
	host.real_ns = t_real;
	host.random = t_random;
	host.serial_write = t_serial;
	host.display_present = t_present;

	ewvm_config_t cfg;
	ewvm_config_default(&cfg);
	cfg.display_mode = EWVM_DISPLAY_NONE;
	cfg.verbose = 0;
	cfg.net_mode = EWVM_NET_NONE;

	char err[256];
	ewvm_vm_t* vm = ewvm_create(&cfg, &host, err, sizeof(err));
	CHECK(vm != NULL, "selftest VM creation");
	if(vm == NULL) {
		fprintf(stderr, "  error: %s\n", err);
		return;
	}
	int stopped = 0;
	for(int i = 0; i < 1000; i++) {
		if(ewvm_step(vm, 1000) != 0) {
			stopped = 1;
			break;
		}
	}
	CHECK(stopped, "selftest guest stops via PSCI SYSTEM_OFF");
	CHECK(!ewvm_running(vm), "VM no longer running");
	CHECK(strstr(th.out, "ewvm selftest") != NULL,
			"guest wrote selftest banner to PL011");
	CHECK(ewvm_exit_code(vm) == 0, "selftest exit code is 0");
	if(strstr(th.out, "ewvm selftest") == NULL)
		fprintf(stderr, "  serial output: '%s'\n", th.out);
	ewvm_destroy(vm);
}

static void test_no_bootable(void) {
	ewvm_config_t cfg;
	ewvm_config_default(&cfg);
	cfg.display_mode = EWVM_DISPLAY_NONE;
	cfg.net_mode = EWVM_NET_NONE;
	const char* path = "/tmp/ewvm_test_empty.img";
	unlink(path);
	snprintf(cfg.disks[0].path, sizeof(cfg.disks[0].path), "%s", path);
	cfg.disks[0].create = 1;
	cfg.disks[0].create_size = 1024 * 1024;
	cfg.ndisks = 1;
	char err[256] = "";
	ewvm_vm_t* vm = ewvm_create(&cfg, NULL, err, sizeof(err));
	CHECK(vm == NULL, "empty disk without kernel/ISO fails to boot");
	CHECK(strstr(err, "no bootable kernel") != NULL,
			"error mentions missing kernel/ISO");
	unlink(path);
}

static void test_disk_io(void) {
	const char* path = "/tmp/ewvm_test_disk.img";
	unlink(path);
	ewvm_disk_cfg_t dc;
	memset(&dc, 0, sizeof(dc));
	snprintf(dc.path, sizeof(dc.path), "%s", path);
	dc.create = 1;
	dc.create_size = 512 * 1024;
	char err[256] = "";
	ewvm_disk_t* d = NULL;
	int r = disk_open(&d, &dc, err, sizeof(err));
	CHECK(r == 0 && d != NULL, "create disk image");
	if(d != NULL) {
		CHECK(disk_size(d) == 512 * 1024, "disk size matches create_size");
		uint8_t wbuf[600];
		for(size_t i = 0; i < sizeof(wbuf); i++)
			wbuf[i] = (uint8_t)(i * 7 + 3);
		CHECK(disk_pwrite(d, 4090, wbuf, sizeof(wbuf)) == 0,
				"unaligned write across cache blocks");
		uint8_t rbuf[600];
		memset(rbuf, 0, sizeof(rbuf));
		CHECK(disk_pread(d, 4090, rbuf, sizeof(rbuf)) == 0,
				"unaligned read back");
		CHECK(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0,
				"disk data matches");
		/* sector level access */
		uint8_t sec[512];
		CHECK(disk_read(d, 0, sec, 1) == 0, "disk_read sector 0");
		uint8_t tail[8];
		CHECK(disk_pread(d, 512 * 1024 - 4, tail, 8) == 0,
				"read beyond EOF zero fills");
		CHECK(tail[0] == 0 && tail[7] == 0, "tail bytes are zero");
		disk_flush(d);
		disk_close(d);
	}
	/* reopen read-only and verify the write reached the file */
	memset(&dc, 0, sizeof(dc));
	snprintf(dc.path, sizeof(dc.path), "%s", path);
	dc.read_only = 1;
	d = NULL;
	if(disk_open(&d, &dc, err, sizeof(err)) == 0 && d != NULL) {
		uint8_t rbuf[16];
		CHECK(disk_pread(d, 4090, rbuf, sizeof(rbuf)) == 0,
				"reopen read");
		CHECK(rbuf[0] == 3, "persisted data readable");
		disk_close(d);
	} else {
		CHECK(0, "reopen disk image");
	}
	unlink(path);
}

static void test_keymap(void) {
	CHECK(ewvm_linux_key_from_ewokos('a') == 30, "key 'a' -> KEY_A");
	CHECK(ewvm_linux_key_from_ewokos('z') == 44, "key 'z' -> KEY_Z");
	CHECK(ewvm_linux_key_from_ewokos('1') == 2, "key '1' -> KEY_1");
	CHECK(ewvm_linux_key_from_ewokos('0') == 11, "key '0' -> KEY_0");
	CHECK(ewvm_linux_key_from_ewokos(13) == 28, "enter -> KEY_ENTER");
	CHECK(ewvm_linux_key_from_ewokos(27) == 1, "esc -> KEY_ESC");
	CHECK(ewvm_linux_key_from_ewokos(5) == 103, "up -> KEY_UP");
	CHECK(ewvm_linux_key_from_ewokos(24) == 108, "down -> KEY_DOWN");
}

int main(void) {
	test_keymap();
	test_selftest();
	test_disk_io();
	test_no_bootable();
	if(g_fail != 0) {
		fprintf(stderr, "ewvm tests: %d failure(s)\n", g_fail);
		return 1;
	}
	printf("ewvm tests: all passed\n");
	return 0;
}
