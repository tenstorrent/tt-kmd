// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only
//
// Test TENSTORRENT_IOCTL_NOC_BLOCK_IO on Keraunos: move a block between a user
// buffer and device memory with the PCIe DMA engine, and check the data
// independently with the scalar NOC_READ/NOC_WRITE ioctls.
//
// Device memory defaults to the SMC scratchpad at SPA 0x12_020E_0000 (SMC-local
// 0xC00E_0000). The firmware image sits near the bottom of the scratchpad; the
// test uses only [addr, addr + bytes). Do not point it at SEP SRAM.
//
// Build:  gcc -O2 -Wall -Wextra -o keraunos_block_io keraunos_block_io.c
// Run:    ./keraunos_block_io <device_id> [-n bytes] [-o user_offset] [-a spa] [-f] [-H]
//           -n N   transfer size, multiple of 8 (default 4096, max 262144)
//           -o N   start the user buffer N bytes into its first page, a
//                  multiple of 8 (default 0): exercises an unaligned pointer
//           -a A   device system address (default 0x12_020E_0000)
//           -H     back the user buffer with a transparent huge page, so that it
//                  is physically contiguous and (without an IOMMU) the driver
//                  moves it in large pieces instead of one page at a time
//           -e     abort test: expect EIO (needs keraunos_hdma_test_nibble=2)
//           -T N   per-request timeout in ms (0 = driver default)
//           -f     verify every word through NOC_READ (default: the first and
//                  last 8 words plus every 64th)
//
// Needs CAP_SYS_ADMIN (run as root). Exit status: 0 PASS, 1 FAIL, 2 usage.

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/types.h>

#define TENSTORRENT_IOCTL_MAGIC 0xFA
#define TENSTORRENT_IOCTL_GET_DEVICE_INFO _IO(TENSTORRENT_IOCTL_MAGIC, 0)
#define TENSTORRENT_IOCTL_NOC_READ        _IO(TENSTORRENT_IOCTL_MAGIC, 18)
#define TENSTORRENT_IOCTL_NOC_WRITE       _IO(TENSTORRENT_IOCTL_MAGIC, 19)
#define TENSTORRENT_IOCTL_NOC_BLOCK_IO    _IO(TENSTORRENT_IOCTL_MAGIC, 0x81)

struct tenstorrent_get_device_info {
	struct { __u32 output_size_bytes; } in;
	struct {
		__u32 output_size_bytes;
		__u16 vendor_id, device_id, subsystem_vendor_id, subsystem_id;
		__u16 bus_dev_fn, max_dma_buf_size_log2, pci_domain, reserved;
	} out;
};

struct tenstorrent_noc_io {
	__u32 argsz;
	__u32 flags;
	__u16 x;
	__u16 y;
	__u8 noc;
	__u8 width;
	__u8 reserved0[2];
	__u64 addr;
	__u64 value;
};

struct tenstorrent_noc_block_io {
	__u32 argsz;
	__u32 flags;
#define TENSTORRENT_NOC_BLOCK_IO_READ	(1 << 0)
#define TENSTORRENT_NOC_BLOCK_IO_WRITE	(1 << 1)
	__u64 user_addr;
	__u64 addr;
	__u64 len;
	__u32 timeout_ms;
	__u32 reserved0;
	__u64 bytes_done;
};

#define DEFAULT_SPA	UINT64_C(0x12020E0000)
#define MAX_BYTES	262144u

static int fd;

static int noc64(unsigned long req, uint64_t spa, uint64_t *v)
{
	struct tenstorrent_noc_io io = {0};

	io.argsz = sizeof(io);
	io.width = 8;
	io.addr = spa;
	if (req == TENSTORRENT_IOCTL_NOC_WRITE)
		io.value = *v;
	if (ioctl(fd, req, &io) < 0)
		return -errno;
	if (req == TENSTORRENT_IOCTL_NOC_READ)
		*v = io.value;
	return 0;
}

static uint64_t pattern(unsigned int salt, unsigned int i)
{
	return ((uint64_t)salt << 56) | ((uint64_t)i << 32) |
	       (UINT64_C(0x9E3779B9) * (i + 1));
}

static uint32_t timeout_ms;

static int block_io(uint32_t flags, void *user, uint64_t addr, uint64_t len,
		    uint64_t *done)
{
	struct tenstorrent_noc_block_io b = {0};
	int rc;

	b.argsz = sizeof(b);
	b.flags = flags;
	b.user_addr = (uint64_t)(uintptr_t)user;
	b.addr = addr;
	b.len = len;
	b.timeout_ms = timeout_ms;
	rc = ioctl(fd, TENSTORRENT_IOCTL_NOC_BLOCK_IO, &b) < 0 ? -errno : 0;
	if (done)
		*done = b.bytes_done;
	return rc;
}

static int expect_err(const char *what, int got, int want)
{
	int ok = got == want;

	printf("  %-34s %s (%s)\n", what, ok ? "ok" : "WRONG",
	       got ? strerror(-got) : "success");
	return ok ? 0 : 1;
}

static int sampled(unsigned int i, unsigned int words, int full)
{
	return full || i < 8 || i >= words - 8 || i % 64 == 0;
}

int main(int argc, char *argv[])
{
	struct tenstorrent_get_device_info info = {0};
	unsigned int bytes = 4096, uoff = 0, words, i, bad, failures = 0;
	uint64_t spa = DEFAULT_SPA, done;
	long page = sysconf(_SC_PAGESIZE);
	int dev_id = -1, full = 0, expect_eio = 0, huge = 0, rc, a;
	const size_t huge_size = (size_t)2 << 20;
	char path[PATH_MAX];
	uint8_t *region, *base;
	uint64_t *buf;
	size_t region_len;

	for (a = 1; a < argc; a++) {
		if (!strcmp(argv[a], "-n") && a + 1 < argc)
			bytes = (unsigned int)strtoul(argv[++a], NULL, 0);
		else if (!strcmp(argv[a], "-o") && a + 1 < argc)
			uoff = (unsigned int)strtoul(argv[++a], NULL, 0);
		else if (!strcmp(argv[a], "-a") && a + 1 < argc)
			spa = strtoull(argv[++a], NULL, 0);
		else if (!strcmp(argv[a], "-f"))
			full = 1;
		else if (!strcmp(argv[a], "-T") && a + 1 < argc)
			timeout_ms = (uint32_t)strtoul(argv[++a], NULL, 0);
		else if (!strcmp(argv[a], "-H"))
			huge = 1;
		else if (!strcmp(argv[a], "-e"))
			expect_eio = 1;
		else if (dev_id < 0 && argv[a][0] != '-')
			dev_id = atoi(argv[a]);
		else
			goto usage;
	}
	if (dev_id < 0 || bytes < 8 || bytes % 8 || bytes > MAX_BYTES ||
	    uoff % 8 || uoff >= (unsigned int)page) {
usage:
		fprintf(stderr, "Usage: %s <device_id> [-n bytes] [-o user_offset] [-a spa] [-f] [-H] [-e] [-T ms]\n",
			argv[0]);
		return 2;
	}
	words = bytes / 8;

	snprintf(path, sizeof(path), "/dev/tenstorrent/%d", dev_id);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 2;
	}
	info.in.output_size_bytes = sizeof(info.out);
	if (ioctl(fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info) < 0 ||
	    info.out.device_id != 0xFEED) {
		fprintf(stderr, "not a Keraunos device\n");
		return 2;
	}

	// With -H: twice the huge page size, so that an aligned huge page fits.
	region_len = huge ? 2 * huge_size : (size_t)bytes + uoff + (size_t)page;
	region = mmap(NULL, region_len, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS | (huge ? 0 : MAP_POPULATE), -1, 0);
	if (region == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	base = region;
	if (huge) {
		FILE *f;
		char line[128];

		base = (uint8_t *)(((uintptr_t)region + huge_size - 1) & ~(huge_size - 1));
		if (madvise(base, huge_size, MADV_HUGEPAGE))
			perror("madvise(MADV_HUGEPAGE)");
		memset(base, 0, huge_size);
		// Say whether the kernel really gave us one; the test still runs if not.
		f = fopen("/proc/self/smaps_rollup", "r");
		while (f && fgets(line, sizeof(line), f))
			if (!strncmp(line, "AnonHugePages:", 14))
				printf("%s", line);
		if (f)
			fclose(f);
	}
	buf = (uint64_t *)(base + uoff);
	printf("device %s: %u bytes, user buffer %p (offset %u in page), device SPA 0x%" PRIx64 "\n",
	       path, bytes, (void *)buf, uoff, spa);

	if (expect_eio) {
		// Abort test: the module was loaded with keraunos_hdma_test_nibble=2,
		// so the engine's local access fails. READ must return EIO
		// and the driver must stay usable.
		printf("\n=== abort path (expects EIO) ===\n");
		failures += expect_err("READ with failing local access",
			block_io(TENSTORRENT_NOC_BLOCK_IO_READ, buf, spa, bytes, &done), -EIO);
		printf("  bytes_done %" PRIu64 "\n", done);
		// WRITE uses the engine's read channel. The firmware's abort test saw
		// no abort for a bad local destination there, so report the result
		// without judging it.
		rc = block_io(TENSTORRENT_NOC_BLOCK_IO_WRITE, buf, spa, bytes, &done);
		printf("  WRITE with failing local access: %s (informational), bytes_done %" PRIu64 "\n",
		       rc ? strerror(-rc) : "success", done);
		goto out;
	}

	printf("\n=== argument checks (no data moves) ===\n");
	failures += expect_err("flags 0", block_io(0, buf, spa, 8, NULL), -EINVAL);
	failures += expect_err("both directions",
		block_io(TENSTORRENT_NOC_BLOCK_IO_READ | TENSTORRENT_NOC_BLOCK_IO_WRITE,
			 buf, spa, 8, NULL), -EINVAL);
	failures += expect_err("len 0", block_io(TENSTORRENT_NOC_BLOCK_IO_READ, buf, spa, 0, NULL), -EINVAL);
	failures += expect_err("len 12 (not a multiple of 8)",
		block_io(TENSTORRENT_NOC_BLOCK_IO_READ, buf, spa, 12, NULL), -EINVAL);
	failures += expect_err("device address misaligned",
		block_io(TENSTORRENT_NOC_BLOCK_IO_READ, buf, spa + 4, 8, NULL), -EINVAL);
	failures += expect_err("user address misaligned",
		block_io(TENSTORRENT_NOC_BLOCK_IO_READ, (uint8_t *)buf + 4, spa, 8, NULL), -EINVAL);
	failures += expect_err("device range past 2^52",
		block_io(TENSTORRENT_NOC_BLOCK_IO_READ, buf, (UINT64_C(1) << 52) - 8, 16, NULL), -EINVAL);
	failures += expect_err("unmapped user buffer",
		block_io(TENSTORRENT_NOC_BLOCK_IO_READ, (void *)0x8, spa, 8, NULL), -EFAULT);

	printf("\n=== WRITE: user buffer -> device ===\n");
	for (i = 0; i < words; i++)
		buf[i] = pattern(0xA1, i);
	// Poison the device words we will check, so stale data cannot pass.
	for (i = 0; i < words; i++)
		if (sampled(i, words, full)) {
			uint64_t p = ~pattern(0xA1, i);

			if (noc64(TENSTORRENT_IOCTL_NOC_WRITE, spa + (uint64_t)i * 8, &p)) {
				printf("  poison [%u] failed\n", i);
				failures++;
				goto out;
			}
		}
	rc = block_io(TENSTORRENT_NOC_BLOCK_IO_WRITE, buf, spa, bytes, &done);
	printf("  ioctl: %s, bytes_done %" PRIu64 " of %u\n", rc ? strerror(-rc) : "ok", done, bytes);
	if (rc || done != bytes)
		failures++;
	for (i = 0, bad = 0; i < words; i++) {
		uint64_t got = 0, want = pattern(0xA1, i);

		if (!sampled(i, words, full))
			continue;
		if (noc64(TENSTORRENT_IOCTL_NOC_READ, spa + (uint64_t)i * 8, &got) || got != want) {
			if (bad++ < 8)
				printf("  [%5u] 0x%016" PRIx64 " expected 0x%016" PRIx64 "  MISMATCH\n", i, got, want);
		}
	}
	printf("  device memory: %u sampled words wrong\n", bad);
	failures += bad ? 1 : 0;

	printf("\n=== READ: device -> user buffer ===\n");
	for (i = 0; i < words; i++)
		buf[i] = ~UINT64_C(0);
	rc = block_io(TENSTORRENT_NOC_BLOCK_IO_READ, buf, spa, bytes, &done);
	printf("  ioctl: %s, bytes_done %" PRIu64 " of %u\n", rc ? strerror(-rc) : "ok", done, bytes);
	if (rc || done != bytes)
		failures++;
	for (i = 0, bad = 0; i < words; i++) {
		if (buf[i] != pattern(0xA1, i)) {
			if (bad++ < 8)
				printf("  [%5u] 0x%016" PRIx64 " expected 0x%016" PRIx64 "  MISMATCH\n",
				       i, buf[i], pattern(0xA1, i));
		}
	}
	printf("  user buffer: %u of %u words wrong\n", bad, words);
	failures += bad ? 1 : 0;

out:
	printf("\n%s\n", failures ? "FAIL" : "PASS");
	munmap(region, region_len);
	close(fd);
	return failures ? 1 : 0;
}
