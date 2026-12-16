// bhtelem: print Blackhole firmware telemetry tags by reading the telemetry
// table from the ARC tile with the driver's NOC_READ ioctl. No dependencies.
//
//   gcc -O2 -Wall -I.. -o bhtelem bhtelem.c
//   bhtelem <device> [tag...]       (default: the harvesting-related tags)
//
// Tags of interest (tt-system-firmware lib/tenstorrent/fw_common/telemetry.h):
//   34 ENABLED_TENSIX_COL   35 ENABLED_ETH   36 ENABLED_GDDR   37 ENABLED_L2CPU
//   59 ENABLED_TENSIX_ROW   79 FW_ACTIVE_CONFIG_0 (bit 3: HDMA channel 1 is the host's)

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include "ioctl.h"

#define ARC_X 8
#define ARC_Y 0
#define RESET_SCRATCH(n) (0x80030400u + (n) * 4)

static int fd;

static uint32_t rd(uint64_t addr)
{
	struct tenstorrent_noc_io io = { .argsz = sizeof(io), .x = ARC_X, .y = ARC_Y, .width = 4, .addr = addr };

	if (ioctl(fd, TENSTORRENT_IOCTL_NOC_READ, &io) != 0) {
		fprintf(stderr, "NOC_READ 0x%llx: %s\n", (unsigned long long)addr, strerror(errno));
		exit(1);
	}
	return (uint32_t)io.value;
}

int main(int argc, char **argv)
{
	static const int default_tags[] = { 34, 59, 36, 35, 37, 79 };
	int tags[64];
	int ntags = 0;
	uint32_t base, data, n;

	if (argc < 2) {
		fprintf(stderr, "usage: bhtelem <device> [tag...]\n");
		return 2;
	}

	fd = open(argv[1], O_RDWR);
	if (fd < 0) {
		perror(argv[1]);
		return 2;
	}

	for (int i = 2; i < argc && ntags < 64; i++)
		tags[ntags++] = atoi(argv[i]);
	if (!ntags) {
		memcpy(tags, default_tags, sizeof(default_tags));
		ntags = sizeof(default_tags) / sizeof(*default_tags);
	}

	base = rd(RESET_SCRATCH(13));
	data = rd(RESET_SCRATCH(12));
	if (base == 0xffffffff || base == 0) {
		fprintf(stderr, "no telemetry table (pointer 0x%08x)\n", base);
		return 1;
	}
	n = rd(base + 4);
	if (n > 1024) {
		fprintf(stderr, "bad telemetry entry count %u\n", n);
		return 1;
	}

	for (uint32_t i = 0; i < n; i++) {
		uint32_t e = rd(base + 8 + i * 4);

		for (int t = 0; t < ntags; t++)
			if ((e & 0xffff) == (uint32_t)tags[t])
				printf("tag %d = 0x%08x\n", tags[t], rd(data + (e >> 16) * 4));
	}
	return 0;
}
