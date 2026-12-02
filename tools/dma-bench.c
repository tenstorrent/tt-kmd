// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only
//
// Host-to-device DMA throughput across many chips from one thread, through
// TENSTORRENT_URING_CMD_DMA_WRITE.
//
// One io_uring serves every chip. Each chip keeps -q requests in flight; each
// request moves -b transfers of the given size, cut at 2 MiB device-address
// boundaries as UMD would. The tool reports aggregate GB/s per transfer size.
// It writes to the destination, so point it at memory nothing else uses.
//
// To Compile (liburing 2.2 or newer):
//  gcc -O2 -Wall -o dma-bench dma-bench.c -luring
//
// To Run:
//  ./dma-bench [-x X] [-y Y] [-a ADDR] [-q DEPTH] [-b BATCH] [-t SECONDS] [-s SIZE]... [DEVICE]...
//
//  -x, -y  destination core (default 17, 12: DRAM on a Blackhole with NOC
//          translation)
//  -a      destination address (default 0x10000000)
//  -q      requests in flight per chip (default 4)
//  -b      transfers per request (default 1)
//  -t      seconds per size (default 2)
//  -s      transfer size, repeatable (default 8K to 4M in powers of two;
//          K and M suffixes are understood)
//
// Devices default to every /dev/tenstorrent/N.

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <liburing.h>

#include "../ioctl.h"

#define FATAL(fmt, ...) do { fprintf(stderr, fmt "\n", ##__VA_ARGS__); exit(1); } while (0)

#define MAX_CHIPS 64
#define MAX_DEPTH 64
#define MAX_SIZES 32
#define WINDOW TENSTORRENT_DMA_WINDOW_SIZE

struct chip {
	const char *path;
	int fd;
	uint64_t src_iova;
	struct tenstorrent_dma_desc *descs[MAX_DEPTH];	// One array per request slot
	uint32_t count;					// Descriptors per request
};

static struct chip chips[MAX_CHIPS];
static unsigned int nchips;

static uint16_t dst_x = 17, dst_y = 12;
static uint64_t dst_addr = 0x10000000;
static unsigned int depth = 4, batch = 1;
static double seconds = 2.0;
static uint64_t sizes[MAX_SIZES];
static unsigned int nsizes;

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint64_t parse_size(const char *s)
{
	char *end;
	uint64_t v = strtoull(s, &end, 0);

	if (*end == 'K' || *end == 'k')
		v <<= 10;
	else if (*end == 'M' || *end == 'm')
		v <<= 20;
	return v;
}

// Build one request: batch transfers of size bytes, each cut at the 2 MiB
// boundaries of the destination. Transfer i goes to its own range, so a
// request of more than 16 MiB touches more than 8 regions and fails with ENOSPC.
static uint32_t build_request(struct tenstorrent_dma_desc *d, uint64_t src, uint64_t size)
{
	uint32_t n = 0;
	unsigned int t;

	for (t = 0; t < batch; t++) {
		uint64_t addr = dst_addr + t * size;
		uint64_t left = size;
		uint64_t off = 0;

		while (left) {
			uint64_t chunk = WINDOW - (addr & (WINDOW - 1));

			if (chunk > left)
				chunk = left;

			if (n == TENSTORRENT_DMA_MAX_DESCS)
				FATAL("%llu bytes x %u transfers needs more than %u descriptors",
				      (unsigned long long)size, batch, TENSTORRENT_DMA_MAX_DESCS);

			memset(&d[n], 0, sizeof(d[n]));
			d[n].src = src + off;
			d[n].addr = addr;
			d[n].size = chunk;
			d[n].x = dst_x;
			d[n].y = dst_y;
			n++;

			addr += chunk;
			off += chunk;
			left -= chunk;
		}
	}

	return n;
}

static void submit(struct io_uring *ring, unsigned int c, unsigned int slot)
{
	struct tenstorrent_dma_write args = {
		.descs = (uintptr_t)chips[c].descs[slot],
		.count = chips[c].count,
	};
	uint32_t cmd_op = TENSTORRENT_URING_CMD_DMA_WRITE;
	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);

	if (!sqe)
		FATAL("submission queue full");

	// See dma-write.c: liburing 2.2 doesn't name the command fields.
	io_uring_prep_rw(IORING_OP_URING_CMD, sqe, chips[c].fd, NULL, 0, 0);
	memcpy((uint8_t *)sqe + offsetof(struct io_uring_sqe, off), &cmd_op, sizeof(cmd_op));
	memcpy((uint8_t *)sqe + offsetof(struct io_uring_sqe, addr3), &args, sizeof(args));
	io_uring_sqe_set_data64(sqe, (uint64_t)c << 32 | slot);
}

static void run_size(struct io_uring *ring, uint64_t size)
{
	uint64_t done = 0;
	unsigned int inflight = 0;
	double start, end, stop_at;
	unsigned int c, s;

	for (c = 0; c < nchips; c++) {
		for (s = 0; s < depth; s++)
			chips[c].count = build_request(chips[c].descs[s], chips[c].src_iova, size);
	}

	start = now();
	stop_at = start + seconds;

	for (c = 0; c < nchips; c++) {
		for (s = 0; s < depth; s++) {
			submit(ring, c, s);
			inflight++;
		}
	}
	io_uring_submit(ring);

	while (inflight) {
		struct io_uring_cqe *cqe;
		int r = io_uring_wait_cqe(ring, &cqe);
		bool more = now() < stop_at;

		if (r < 0)
			FATAL("io_uring_wait_cqe: %s", strerror(-r));

		do {
			uint64_t data = io_uring_cqe_get_data64(cqe);

			if (cqe->res < 0)
				FATAL("%s: DMA_WRITE: %s", chips[data >> 32].path, strerror(-cqe->res));

			io_uring_cqe_seen(ring, cqe);
			inflight--;
			done++;

			if (more) {
				submit(ring, data >> 32, data & 0xffffffff);
				inflight++;
			}
		} while (io_uring_peek_cqe(ring, &cqe) == 0);

		io_uring_submit(ring);
	}

	end = now();

	printf("%8llu KiB x %u: %10.2f GB/s  (%llu requests, %.2f s)\n",
	       (unsigned long long)(size >> 10), batch,
	       done * size * batch / (end - start) / 1e9,
	       (unsigned long long)done, end - start);
}

static void open_chip(const char *path, uint64_t src_bytes, void *src)
{
	struct tenstorrent_pin_pages pin = { 0 };
	struct chip *chip = &chips[nchips];
	unsigned int s;

	if (nchips == MAX_CHIPS)
		FATAL("too many devices");

	chip->path = path;
	chip->fd = open(path, O_RDWR | O_CLOEXEC);
	if (chip->fd < 0)
		FATAL("open %s: %s", path, strerror(errno));

	// Every chip reads the same host buffer, pinned once per fd.
	pin.in.output_size_bytes = sizeof(pin.out);
	pin.in.virtual_address = (uintptr_t)src;
	pin.in.size = src_bytes;
	if (ioctl(chip->fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin) != 0)
		FATAL("%s: PIN_PAGES: %s", path, strerror(errno));
	chip->src_iova = pin.out.physical_address;

	for (s = 0; s < depth; s++) {
		chip->descs[s] = calloc(TENSTORRENT_DMA_MAX_DESCS, sizeof(*chip->descs[s]));
		if (!chip->descs[s])
			FATAL("out of memory");
	}

	nchips++;
}

int main(int argc, char *argv[])
{
	struct io_uring ring;
	uint64_t max_size = 0, src_bytes;
	size_t page = sysconf(_SC_PAGESIZE);
	void *src;
	unsigned int i;
	glob_t g;
	int opt;
	int r;

	while ((opt = getopt(argc, argv, "x:y:a:q:b:t:s:")) != -1) {
		switch (opt) {
		case 'x': dst_x = strtoul(optarg, NULL, 0); break;
		case 'y': dst_y = strtoul(optarg, NULL, 0); break;
		case 'a': dst_addr = strtoull(optarg, NULL, 0); break;
		case 'q': depth = strtoul(optarg, NULL, 0); break;
		case 'b': batch = strtoul(optarg, NULL, 0); break;
		case 't': seconds = strtod(optarg, NULL); break;
		case 's':
			if (nsizes == MAX_SIZES)
				FATAL("too many sizes");
			sizes[nsizes++] = parse_size(optarg);
			break;
		default:
			FATAL("Usage: %s [-x X] [-y Y] [-a ADDR] [-q DEPTH] [-b BATCH] [-t SECONDS] [-s SIZE]... [DEVICE]...",
			      argv[0]);
		}
	}

	if (depth == 0 || depth > MAX_DEPTH || batch == 0)
		FATAL("-q must be 1..%u and -b at least 1", MAX_DEPTH);

	if (nsizes == 0) {
		for (uint64_t s = 8 << 10; s <= 4 << 20; s <<= 1)
			sizes[nsizes++] = s;
	}

	for (i = 0; i < nsizes; i++) {
		if (sizes[i] == 0 || sizes[i] % 4)
			FATAL("sizes must be non-zero multiples of 4");
		if (sizes[i] > max_size)
			max_size = sizes[i];
	}

	// One source big enough for the largest request.
	src_bytes = (max_size * batch + page - 1) / page * page;
	src = aligned_alloc(page, src_bytes);
	if (!src)
		FATAL("can't allocate %llu bytes", (unsigned long long)src_bytes);
	memset(src, 0xA5, src_bytes);

	if (optind < argc) {
		for (i = optind; i < (unsigned int)argc; i++)
			open_chip(argv[i], src_bytes, src);
	} else {
		if (glob("/dev/tenstorrent/[0-9]*", 0, NULL, &g) != 0)
			FATAL("no devices");
		for (i = 0; i < g.gl_pathc; i++)
			open_chip(g.gl_pathv[i], src_bytes, src);
	}

	r = io_uring_queue_init(nchips * depth, &ring, 0);
	if (r < 0)
		FATAL("io_uring_queue_init: %s", strerror(-r));

	printf("%u chips, %u requests in flight per chip, %u transfers per request, to (%u, %u) 0x%llx\n",
	       nchips, depth, batch, dst_x, dst_y, (unsigned long long)dst_addr);

	for (i = 0; i < nsizes; i++)
		run_size(&ring, sizes[i]);

	io_uring_queue_exit(&ring);
	return 0;
}
