/* ewvm command line frontend. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <ewvm/ewvm.h>

int host_run(const ewvm_config_t* cfg);

static int parse_size(const char* s, uint64_t* out) {
	if(s == NULL || *s == '\0')
		return -1;
	char* end = NULL;
	unsigned long long v = strtoull(s, &end, 0);
	if(end == s)
		return -1;
	uint64_t mult = 1;
	if(*end != '\0') {
		char c = (char)toupper((unsigned char)*end);
		if(c == 'K') mult = 1024ULL;
		else if(c == 'M') mult = 1024ULL * 1024;
		else if(c == 'G') mult = 1024ULL * 1024 * 1024;
		else return -1;
		end++;
		if(*end != '\0' && (toupper((unsigned char)*end) == 'B'))
			end++;
		if(*end != '\0')
			return -1;
	}
	*out = (uint64_t)v * mult;
	return 0;
}

static int add_disk_cfg(ewvm_config_t* cfg, const char* path,
		int is_iso, int allow_create, uint64_t create_size) {
	if(cfg->ndisks >= EWVM_MAX_DISKS) {
		fprintf(stderr, "ewvm: too many disks (max %d)\n", EWVM_MAX_DISKS);
		return -1;
	}
	ewvm_disk_cfg_t* d = &cfg->disks[cfg->ndisks++];
	memset(d, 0, sizeof(*d));
	snprintf(d->path, sizeof(d->path), "%s", path);
	d->is_iso = is_iso;
	d->read_only = is_iso;
	d->create = allow_create;
	d->create_size = create_size;
	return 0;
}

int main(int argc, char** argv) {
	ewvm_config_t cfg;
	ewvm_config_default(&cfg);

	int create = 0;
	uint64_t create_size = 512ULL * 1024 * 1024;
	int rc = 0;

	for(int i = 1; i < argc; i++) {
		const char* a = argv[i];
		if(strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
			ewvm_config_usage();
			return 0;
		}
		if(strcmp(a, "--kernel") == 0 && i + 1 < argc) {
			snprintf(cfg.kernel, sizeof(cfg.kernel), "%s", argv[++i]);
		} else if(strcmp(a, "--initrd") == 0 && i + 1 < argc) {
			snprintf(cfg.initrd, sizeof(cfg.initrd), "%s", argv[++i]);
		} else if((strcmp(a, "--append") == 0 ||
				strcmp(a, "--cmdline") == 0) && i + 1 < argc) {
			snprintf(cfg.cmdline, sizeof(cfg.cmdline), "%s", argv[++i]);
		} else if(strcmp(a, "--cdrom") == 0 && i + 1 < argc) {
			if(add_disk_cfg(&cfg, argv[++i], 1, 0, 0) != 0)
				return 1;
		} else if(strcmp(a, "--disk") == 0 && i + 1 < argc) {
			if(add_disk_cfg(&cfg, argv[++i], 0, create,
					create ? create_size : 0) != 0)
				return 1;
		} else if(strcmp(a, "--create") == 0) {
			create = 1;
		} else if(strcmp(a, "--disk-size") == 0 && i + 1 < argc) {
			if(parse_size(argv[++i], &create_size) != 0) {
				fprintf(stderr, "ewvm: invalid --disk-size\n");
				return 1;
			}
		} else if(strcmp(a, "--mem") == 0 && i + 1 < argc) {
			if(parse_size(argv[++i], &cfg.mem_size) != 0) {
				fprintf(stderr, "ewvm: invalid --mem\n");
				return 1;
			}
		} else if(strcmp(a, "--net") == 0 && i + 1 < argc) {
			const char* m = argv[++i];
			if(strcmp(m, "none") == 0)
				cfg.net_mode = EWVM_NET_NONE;
			else if(strcmp(m, "nat") == 0)
				cfg.net_mode = EWVM_NET_NAT;
			else {
				fprintf(stderr, "ewvm: unknown net mode '%s'\n", m);
				return 1;
			}
		} else if(strcmp(a, "--gpu") == 0 && i + 1 < argc) {
			unsigned w = 0, h = 0;
			if(sscanf(argv[++i], "%ux%u", &w, &h) != 2 ||
					w == 0 || h == 0) {
				fprintf(stderr, "ewvm: --gpu expects WxH (e.g. 800x600)\n");
				return 1;
			}
			cfg.gpu_enabled = 1;
			cfg.gpu_width = w;
			cfg.gpu_height = h;
		} else if(strcmp(a, "--nogpu") == 0) {
			cfg.gpu_enabled = 0;
		} else if(strcmp(a, "--noinput") == 0) {
			cfg.input_enabled = 0;
		} else if(strcmp(a, "--serial") == 0 && i + 1 < argc) {
			snprintf(cfg.serial_path, sizeof(cfg.serial_path), "%s",
					argv[++i]);
		} else if(strcmp(a, "--headless") == 0) {
			cfg.display_mode = EWVM_DISPLAY_NONE;
		} else if(strcmp(a, "--verbose") == 0 || strcmp(a, "-v") == 0) {
			cfg.verbose = 1;
		} else if(a[0] == '-' && a[1] != '\0') {
			fprintf(stderr, "ewvm: unknown option '%s'\n", a);
			ewvm_config_usage();
			return 1;
		} else {
			/* positional argument: raw disk image */
			if(add_disk_cfg(&cfg, a, 0, create,
					create ? create_size : 0) != 0)
				return 1;
		}
	}
	/* --create/--disk-size may appear before or after the disk args. */
	if(create) {
		for(int i = 0; i < cfg.ndisks; i++) {
			if(cfg.disks[i].is_iso)
				continue;
			cfg.disks[i].create = 1;
			cfg.disks[i].create_size = create_size;
		}
	}
	rc = host_run(&cfg);
	return rc;
}
