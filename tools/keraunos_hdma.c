// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only
//
// Keraunos PCIe DMA (DesignWare HDMA) test, programmed from userspace.
//
// Moves data between a pinned host page and device memory with the endpoint's
// own DMA engine, in both directions, then checks the data on the other side.
// Prototype for the block NOC IO ioctls: the KMD will end up programming the
// same registers, and firmware may eventually own them.
//
// Registers. The HDMA block (HDMA v0 layout, DBI + 0x38_0000) is reached the
// way the firmware reaches it, as SMN/KLA 0x1843_0000: SysOut0[3] for the SMC,
// SysIn0 entries 8-11 for the host (BAR2 + 0x2_0000). Here that goes through
// the KMD's kernel-mediated scalar access (NOC_READ/NOC_WRITE with
// TENSTORRENT_NOC_FLAG_KLA), so no BAR is mapped. Channel n lives at
// 0x200 * n; the read (H2D) channel is at +0x100 from the write (D2H) one.
//
// Addresses. The host side of a transfer is the address PIN_PAGES returns (IOVA
// under an IOMMU, physical otherwise). The device side is a BAR0 offset: the
// firmware's DMA test reaches its buffers "at their BAR0 offset", i.e. the
// engine's local AXI address goes through the same APP_IN0 table the host's
// BAR0 does. -L gives that offset. -S gives the system address the same bytes
// have, which is how this tool seeds and checks device memory with NOC_READ and
// NOC_WRITE. They must name the same memory; the defaults do:
//
//   -L 0x460E_0000    APP_IN0 entry 70 + 0xE_0000
//   -S 0x12_020E_0000 Keraunos config 0x12_0200_0000 + 0xE_0000 = SMC-local
//                     0xC00E_0000 (KLA 0x080E_0000), the middle of the SMC
//                     scratchpad. keraunos_firewall_ro wrote and read this
//                     word through both the BAR0/APP (SPA) and BAR2/SYS (KLA)
//                     paths on emulation without trouble.
//
// Do not point it at SEP SRAM (SPA 0x12_0180_0000): reading it wedged the
// emulator (see keraunos_read32.c).
//
// Safety. The tool writes only the registers of the one channel it was asked
// to use, saves and restores them, and leaves the channel's interrupt output
// off, so the SMC firmware's PLIC 120 handler never sees an edma_int. It also
// writes the device buffer it was given. A bad -L can still produce an AXI
// error (the channel ends in ABORT, which the tool reports) and, on emulation,
// has hung the SoC before: take addresses from docs/grendel-testable-addresses.md.
//
// Build:  gcc -O2 -Wall -Wextra -o keraunos_hdma keraunos_hdma.c
// Run:    ./keraunos_hdma <device_id> [options]
//           -p        probe: read the channel registers and stop
//           -c N      channel 0-3 (default 0)
//           -n BYTES  transfer size, multiple of 8, at most one page (default 256)
//           -d DIR    d2h, h2d or both (default both)
//           -L OFF    device buffer, as a BAR0 offset
//           -S SPA    device buffer, as a system address
//           -t N      status polls before giving up (default 200)
//           -v        dump the channel registers after each transfer
//
// Exit status: 0 PASS, 1 FAIL, 2 usage or environment error.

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

// --- Driver definitions (mirror of ioctl.h) ---------------------------------
#define TENSTORRENT_IOCTL_MAGIC 0xFA
#define TENSTORRENT_IOCTL_GET_DEVICE_INFO _IO(TENSTORRENT_IOCTL_MAGIC, 0)
#define TENSTORRENT_IOCTL_PIN_PAGES       _IO(TENSTORRENT_IOCTL_MAGIC, 7)
#define TENSTORRENT_IOCTL_UNPIN_PAGES     _IO(TENSTORRENT_IOCTL_MAGIC, 10)
#define TENSTORRENT_IOCTL_NOC_READ        _IO(TENSTORRENT_IOCTL_MAGIC, 18)
#define TENSTORRENT_IOCTL_NOC_WRITE       _IO(TENSTORRENT_IOCTL_MAGIC, 19)

struct tenstorrent_get_device_info {
	struct { __u32 output_size_bytes; } in;
	struct {
		__u32 output_size_bytes;
		__u16 vendor_id, device_id, subsystem_vendor_id, subsystem_id;
		__u16 bus_dev_fn, max_dma_buf_size_log2, pci_domain, reserved;
	} out;
};

struct tenstorrent_pin_pages {
	struct {
		__u32 output_size_bytes;
		__u32 flags;
		__u64 virtual_address;
		__u64 size;
	} in;
	struct {
		__u64 physical_address;	// or IOVA
	} out;
};

struct tenstorrent_unpin_pages {
	struct {
		__u64 virtual_address;
		__u64 size;
		__u64 reserved;
	} in;
	struct {
	} out;
};

struct tenstorrent_noc_io {
	__u32 argsz;
	__u32 flags;
#define TENSTORRENT_NOC_FLAG_KLA	(1 << 0)
	__u16 x;
	__u16 y;
	__u8 noc;
	__u8 width;
	__u8 reserved0[2];
	__u64 addr;
	__u64 value;
};

// --- HDMA registers (offsets within a channel; see chippy pcie_dma_abort_test)
#define HDMA_KLA		UINT64_C(0x18430000)
#define HDMA_CH_STRIDE		0x200u
#define HDMA_RD_OFFSET		0x100u
#define HDMA_MAX_CH		4u

#define H_CH_EN			0x00u
#define H_DOORBELL		0x04u
#define H_XFER_SIZE		0x1Cu
#define H_SAR_LO		0x20u
#define H_SAR_HI		0x24u
#define H_DAR_LO		0x28u
#define H_DAR_HI		0x2Cu
#define H_CONTROL1		0x34u
#define H_CH_STAT		0x80u
#define H_INT_STAT		0x84u
#define H_INT_SETUP		0x88u
#define H_INT_CLEAR		0x8Cu

#define INT_STOP		(1u << 0)
#define INT_WATERMARK		(1u << 1)
#define INT_ABORT		(1u << 2)
#define DB_START		1u
#define DB_STOP			2u

#define CH_STAT_MASK		3u
#define CH_STAT_RUNNING		1u
#define CH_STAT_ABORTED		2u
#define CH_STAT_STOPPED		3u
#define ABORT_POLLS		20u	// consecutive stopped-with-bytes-left polls

// Everything a transfer writes, saved first and restored afterwards. CH_EN goes
// first so the channel is disabled before the rest are put back.
static const unsigned int saved_regs[] = {
	H_CH_EN, H_CONTROL1, H_INT_SETUP, H_XFER_SIZE,
	H_SAR_LO, H_SAR_HI, H_DAR_LO, H_DAR_HI,
};
#define NSAVED (sizeof(saved_regs) / sizeof(saved_regs[0]))

// Defaults for the device buffer (see the header comment).
#define DEFAULT_LOCAL_BAR0_OFF	UINT64_C(0x460E0000)
#define DEFAULT_LOCAL_SPA	UINT64_C(0x12020E0000)

struct opts {
	unsigned int ch;
	unsigned int bytes;
	unsigned int polls;
	int do_d2h, do_h2d, probe, verbose;
	uint64_t local_off, local_spa;
};

static int noc_io(int fd, unsigned long req, uint32_t flags, uint64_t addr,
		  uint8_t width, uint64_t *value)
{
	struct tenstorrent_noc_io io = {0};

	io.argsz = sizeof(io);
	io.flags = flags;
	io.width = width;
	io.addr = addr;
	if (req == TENSTORRENT_IOCTL_NOC_WRITE)
		io.value = *value;
	if (ioctl(fd, req, &io) < 0)
		return -errno;
	if (req == TENSTORRENT_IOCTL_NOC_READ)
		*value = io.value;
	return 0;
}

static int reg_read(int fd, uint64_t base, unsigned int reg, uint32_t *v)
{
	uint64_t tmp = 0;
	int rc = noc_io(fd, TENSTORRENT_IOCTL_NOC_READ, TENSTORRENT_NOC_FLAG_KLA,
			base + reg, 4, &tmp);

	*v = (uint32_t)tmp;
	return rc;
}

static int reg_write(int fd, uint64_t base, unsigned int reg, uint32_t v)
{
	uint64_t tmp = v;

	return noc_io(fd, TENSTORRENT_IOCTL_NOC_WRITE, TENSTORRENT_NOC_FLAG_KLA,
		      base + reg, 4, &tmp);
}

static int mem_read64(int fd, uint64_t spa, uint64_t *v)
{
	return noc_io(fd, TENSTORRENT_IOCTL_NOC_READ, 0, spa, 8, v);
}

static int mem_write64(int fd, uint64_t spa, uint64_t v)
{
	return noc_io(fd, TENSTORRENT_IOCTL_NOC_WRITE, 0, spa, 8, &v);
}

static uint64_t chan_base(unsigned int ch, int rd)
{
	return HDMA_KLA + (uint64_t)ch * HDMA_CH_STRIDE + (rd ? HDMA_RD_OFFSET : 0);
}

static uint64_t pattern(unsigned int salt, unsigned int i)
{
	return ((uint64_t)salt << 56) | ((uint64_t)i << 40) |
	       (UINT64_C(0x0123456789) ^ ((uint64_t)i * UINT64_C(0x01010101)));
}

static uint64_t parse_num(const char *s)
{
	char clean[64];
	size_t j = 0;

	for (; *s && j < sizeof(clean) - 1; s++)
		if (*s != '_')
			clean[j++] = *s;
	clean[j] = 0;
	return strtoull(clean, NULL, 0);
}

static void dump_channel(int fd, uint64_t base, const char *what)
{
	static const struct { unsigned int reg; const char *name; } regs[] = {
		{ H_CH_EN, "CH_EN" }, { H_CONTROL1, "CONTROL1" },
		{ H_XFER_SIZE, "XFER_SIZE" }, { H_SAR_LO, "SAR_LO" },
		{ H_SAR_HI, "SAR_HI" }, { H_DAR_LO, "DAR_LO" },
		{ H_DAR_HI, "DAR_HI" }, { H_CH_STAT, "CH_STAT" },
		{ H_INT_STAT, "INT_STAT" }, { H_INT_SETUP, "INT_SETUP" },
	};
	size_t i;

	printf("  %s @ KLA 0x%" PRIx64 "\n", what, base);
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		uint32_t v;
		int rc = reg_read(fd, base, regs[i].reg, &v);

		if (rc)
			printf("    +0x%02x %-9s ERROR %s\n", regs[i].reg,
			       regs[i].name, strerror(-rc));
		else
			printf("    +0x%02x %-9s 0x%08x\n", regs[i].reg,
			       regs[i].name, v);
	}
}

// Run one block-mode transfer on a channel. Returns 0 if the channel reached
// STOP, a negative errno for a register access failure or timeout, and 1 if
// the channel ended in ABORT.
static int hdma_run(int fd, const struct opts *o, int rd, uint64_t sar,
		    uint64_t dar)
{
	const uint64_t base = chan_base(o->ch, rd);
	uint32_t save[NSAVED], ist = 0, cst = 0, left = 0;
	unsigned int stuck = 0;
	const char *how = "no completion indication";
	unsigned int i, n;
	int rc, ret = -ETIMEDOUT;

	for (i = 0; i < NSAVED; i++) {
		rc = reg_read(fd, base, saved_regs[i], &save[i]);
		if (rc)
			return rc;
	}

	// Clear stale status, enable the channel, unmask STOP and ABORT in the
	// status register. The local interrupt-enable bits are left alone so the
	// SMC never sees the completion.
	rc = reg_write(fd, base, H_INT_CLEAR, INT_STOP | INT_WATERMARK | INT_ABORT);
	rc = rc ?: reg_write(fd, base, H_CH_EN, 1);
	rc = rc ?: reg_write(fd, base, H_INT_SETUP,
			     save[2] & ~(INT_STOP | INT_ABORT));
	rc = rc ?: reg_write(fd, base, H_CONTROL1, 0);	// block mode
	rc = rc ?: reg_write(fd, base, H_XFER_SIZE, o->bytes);
	rc = rc ?: reg_write(fd, base, H_SAR_LO, (uint32_t)sar);
	rc = rc ?: reg_write(fd, base, H_SAR_HI, (uint32_t)(sar >> 32));
	rc = rc ?: reg_write(fd, base, H_DAR_LO, (uint32_t)dar);
	rc = rc ?: reg_write(fd, base, H_DAR_HI, (uint32_t)(dar >> 32));
	if (rc)
		goto restore;

	rc = reg_write(fd, base, H_DOORBELL, DB_START);
	if (rc)
		goto restore;

	// INT_STAT only latches STOP/ABORT when the channel's local interrupt
	// enables are on, and those raise edma_int into the SMC, so they stay off.
	// Without them completion shows as: stopped, nothing left to move.
	// An abort shows in CH_STAT even though INT_STAT does not latch it;
	// stopped with bytes left, for several polls in a row, is taken as one too.
	for (n = 0; n < o->polls; n++) {
		rc = reg_read(fd, base, H_INT_STAT, &ist);
		rc = rc ?: reg_read(fd, base, H_CH_STAT, &cst);
		rc = rc ?: reg_read(fd, base, H_XFER_SIZE, &left);
		if (rc)
			goto restore;
		if (ist & (INT_STOP | INT_ABORT)) {
			ret = (ist & INT_ABORT) ? 1 : 0;
			how = "INT_STAT";
			break;
		}
		if ((cst & CH_STAT_MASK) == CH_STAT_ABORTED) {
			ret = 1;
			how = "CH_STAT aborted";
			break;
		}
		if ((cst & CH_STAT_MASK) == CH_STAT_STOPPED) {
			if (left == 0) {
				ret = 0;
				how = "CH_STAT stopped, XFER_SIZE 0";
				break;
			}
			if (++stuck >= ABORT_POLLS) {
				ret = 1;
				how = "CH_STAT stopped with bytes left";
				break;
			}
		} else {
			stuck = 0;
		}
	}
	printf("  %s channel %u: %u poll%s, INT_STAT 0x%x, CH_STAT 0x%x, XFER_SIZE %u: %s%s\n",
	       rd ? "read (H2D)" : "write (D2H)", o->ch, n + 1 > o->polls ? o->polls : n + 1,
	       n ? "s" : "", ist, cst, left, how,
	       ret == 1 ? "  ABORT" : ret == 0 ? "" : "  TIMEOUT");

	if (ret == -ETIMEDOUT && (cst & CH_STAT_MASK) == CH_STAT_RUNNING) {
		// Still running: stop it rather than leave it with our buffers.
		(void)reg_write(fd, base, H_DOORBELL, DB_STOP);
		fprintf(stderr, "  channel still running after %u polls; sent STOP\n",
			o->polls);
	}
	if (o->verbose)
		dump_channel(fd, base, rd ? "read channel" : "write channel");
	rc = 0;

restore:
	(void)reg_write(fd, base, H_INT_CLEAR, INT_STOP | INT_WATERMARK | INT_ABORT);
	for (i = 0; i < NSAVED; i++)
		(void)reg_write(fd, base, saved_regs[i], save[i]);
	return rc ? rc : ret;
}

static int check_buf(const volatile uint64_t *buf, unsigned int words,
		     unsigned int salt, const char *what)
{
	unsigned int i, bad = 0;

	for (i = 0; i < words; i++) {
		uint64_t want = pattern(salt, i);

		if (buf[i] != want) {
			if (bad++ < 8)
				printf("  [%3u] 0x%016" PRIx64 "  expected 0x%016" PRIx64
				       "  MISMATCH\n", i, (uint64_t)buf[i], want);
		}
	}
	printf("  %s: %u of %u words wrong\n", what, bad, words);
	return bad ? 1 : 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s <device_id> [-p] [-c ch] [-n bytes] [-d d2h|h2d|both]\n"
		"          [-L bar0_offset] [-S spa] [-t polls] [-v]\n", prog);
}

int main(int argc, char *argv[])
{
	char dev_path[PATH_MAX];
	struct tenstorrent_get_device_info info = {0};
	struct tenstorrent_pin_pages pin = {0};
	struct tenstorrent_unpin_pages unpin = {0};
	struct opts o = {
		.ch = 0, .bytes = 256, .polls = 200, .do_d2h = 1, .do_h2d = 1,
		.local_off = DEFAULT_LOCAL_BAR0_OFF, .local_spa = DEFAULT_LOCAL_SPA,
	};
	const char *prog = argv[0];
	long page = sysconf(_SC_PAGESIZE);
	volatile uint64_t *buf = NULL;
	uint64_t host;
	int dev_id = -1, fd, rc, i, failures = 0, ret = 1;
	unsigned int words, w;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p")) {
			o.probe = 1;
		} else if (!strcmp(argv[i], "-v")) {
			o.verbose = 1;
		} else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
			o.ch = (unsigned int)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
			o.bytes = (unsigned int)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
			o.polls = (unsigned int)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-L") && i + 1 < argc) {
			o.local_off = parse_num(argv[++i]);
		} else if (!strcmp(argv[i], "-S") && i + 1 < argc) {
			o.local_spa = parse_num(argv[++i]);
		} else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
			const char *d = argv[++i];

			o.do_d2h = !strcmp(d, "d2h") || !strcmp(d, "both");
			o.do_h2d = !strcmp(d, "h2d") || !strcmp(d, "both");
			if (!o.do_d2h && !o.do_h2d) {
				usage(prog);
				return 2;
			}
		} else if (dev_id < 0 && argv[i][0] != '-') {
			dev_id = atoi(argv[i]);
		} else {
			usage(prog);
			return 2;
		}
	}
	if (dev_id < 0 || o.ch >= HDMA_MAX_CH || o.polls < 1 || o.bytes < 8 ||
	    o.bytes > page || (o.bytes & 7)) {
		// 8-byte words: the pattern and the NOC accesses are 64-bit.
		usage(prog);
		fprintf(stderr, "bytes must be a multiple of 8, 8..%ld; channel 0-%u\n",
			page, HDMA_MAX_CH - 1);
		return 2;
	}
	words = o.bytes / 8;

	snprintf(dev_path, sizeof(dev_path), "/dev/tenstorrent/%d", dev_id);
	fd = open(dev_path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", dev_path, strerror(errno));
		return 2;
	}

	info.in.output_size_bytes = sizeof(info.out);
	if (ioctl(fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info) < 0) {
		fprintf(stderr, "GET_DEVICE_INFO: %s\n", strerror(errno));
		goto out_close;
	}
	if (info.out.device_id != 0xFEED) {
		fprintf(stderr, "device id 0x%04x is not Keraunos (0xFEED)\n",
			info.out.device_id);
		ret = 2;
		goto out_close;
	}

	// --- probe: registers only -------------------------------------------
	{
		uint32_t en, stat;
		int rc_en = reg_read(fd, chan_base(o.ch, 0), H_CH_EN, &en);
		int rc_st = reg_read(fd, chan_base(o.ch, 0), H_CH_STAT, &stat);

		printf("device      %s\n", dev_path);
		dump_channel(fd, chan_base(o.ch, 0), "write channel");
		dump_channel(fd, chan_base(o.ch, 1), "read channel");
		if (rc_en || rc_st || (en == 0xFFFFFFFF && stat == 0xFFFFFFFF)) {
			fprintf(stderr, "HDMA registers do not respond (en 0x%x, stat 0x%x)\n",
				en, stat);
			ret = 2;
			goto out_close;
		}
	}
	if (o.probe) {
		ret = 0;
		goto out_close;
	}

	// --- host buffer ----------------------------------------------------
	buf = mmap(NULL, page, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (buf == MAP_FAILED) {
		fprintf(stderr, "mmap: %s\n", strerror(errno));
		buf = NULL;
		goto out_close;
	}
	memset((void *)buf, 0, page);

	pin.in.output_size_bytes = sizeof(pin.out);
	pin.in.virtual_address = (uint64_t)(uintptr_t)buf;
	pin.in.size = page;
	if (ioctl(fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin) < 0) {
		fprintf(stderr, "PIN_PAGES: %s\n", strerror(errno));
		goto out_unmap;
	}
	host = pin.out.physical_address;

	printf("\nhost buffer VA 0x%" PRIx64 ", DMA address 0x%" PRIx64 "\n",
	       (uint64_t)(uintptr_t)buf, host);
	printf("device buffer BAR0 offset 0x%" PRIx64 ", SPA 0x%" PRIx64 "\n",
	       o.local_off, o.local_spa);
	printf("%u bytes, channel %u\n", o.bytes, o.ch);

	// --- device -> host (write channel) ---------------------------------
	if (o.do_d2h) {
		printf("\n=== D2H: device buffer -> host (write channel) ===\n");
		for (w = 0; w < words; w++) {
			rc = mem_write64(fd, o.local_spa + (uint64_t)w * 8, pattern(0xD2, w));
			if (rc) {
				printf("  seed [%u] SPA 0x%" PRIx64 " ERROR %s\n", w,
				       o.local_spa + (uint64_t)w * 8, strerror(-rc));
				failures++;
				goto skip_d2h;
			}
		}
		for (w = 0; w < words; w++)
			buf[w] = ~UINT64_C(0);
		__sync_synchronize();

		rc = hdma_run(fd, &o, 0, o.local_off, host);
		if (rc) {
			printf("  transfer failed: %s (checking the data anyway)\n",
			       rc == 1 ? "ABORT" : strerror(-rc));
			failures++;
		}
		__sync_synchronize();
		failures += check_buf(buf, words, 0xD2, "host buffer") && !rc;
	}
skip_d2h:

	// --- host -> device (read channel) ----------------------------------
	if (o.do_h2d) {
		printf("\n=== H2D: host -> device buffer (read channel) ===\n");
		for (w = 0; w < words; w++) {
			buf[w] = pattern(0x2D, w);
			if (mem_write64(fd, o.local_spa + (uint64_t)w * 8, 0)) {
				printf("  clear [%u] failed\n", w);
				failures++;
				goto skip_h2d;
			}
		}
		__sync_synchronize();

		rc = hdma_run(fd, &o, 1, host, o.local_off);
		if (rc) {
			printf("  transfer failed: %s\n",
			       rc == 1 ? "ABORT" : strerror(-rc));
			failures++;
		} else {
			unsigned int bad = 0;

			for (w = 0; w < words; w++) {
				uint64_t got = 0, want = pattern(0x2D, w);

				rc = mem_read64(fd, o.local_spa + (uint64_t)w * 8, &got);
				if (rc || got != want) {
					if (bad++ < 8)
						printf("  [%3u] 0x%016" PRIx64 "  expected 0x%016"
						       PRIx64 "  %s\n", w, got, want,
						       rc ? strerror(-rc) : "MISMATCH");
				}
			}
			printf("  device buffer: %u of %u words wrong\n", bad, words);
			failures += bad ? 1 : 0;
		}
	}
skip_h2d:

	printf("\n%s\n", failures ? "FAIL" : "PASS");
	ret = failures ? 1 : 0;

	unpin.in.virtual_address = (uint64_t)(uintptr_t)buf;
	unpin.in.size = page;
	if (ioctl(fd, TENSTORRENT_IOCTL_UNPIN_PAGES, &unpin) < 0)
		fprintf(stderr, "UNPIN_PAGES: %s\n", strerror(errno));
out_unmap:
	munmap((void *)buf, page);
out_close:
	close(fd);
	return ret;
}
