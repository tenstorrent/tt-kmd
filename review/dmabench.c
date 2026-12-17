// dmabench: workload-shaped benchmark and verifier for
// TENSTORRENT_IOCTL_DMA_WRITE on Blackhole (blocking ioctl, caller-owned
// windows).
//
// One thread per device. A workload generator emits a stream of (endpoint,
// address, size) writes; a packer groups them into chains that touch no more
// regions than the thread has data windows; a binder points windows at the
// regions with CONFIGURE_TLB (only when a window's target changes) and turns
// the writes into descriptors.
//
// Build: gcc -O2 -Wall -pthread -I.. -o dmabench dmabench.c
//
// Blackhole endpoints used (translated coordinates, tt-isa-documentation
// BlackholeA0/NoC/Coordinates.md):
//   DRAM:   8 banks of 4 GiB at x in {17,18}, y in {12,15,18,21}
//   Tensix: 140 tiles at x in {1..7, 10..16}, y in {2..11}, 1536 KiB of L1 each

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "ioctl.h"

#define FATAL(fmt, ...) do { fprintf(stderr, "dmabench: " fmt "\n", ##__VA_ARGS__); exit(2); } while (0)

#define SZ_2M (1ull << 21)
#define SZ_4G (1ull << 32)
#define MAXDEV 32
#define MAXWIN 128
#define NBANKS 8
#define MAXCOLS 14
#define L1_BASE 0x80000ull	// Scribble on the top 1 MiB of each L1
#define L1_SPAN 0x100000ull

enum workload { WL_SEQ, WL_KV, WL_L1, WL_SCATTER, WL_MIX };

static const char *const wl_names[] = { "seq", "kv", "l1", "scatter", "mix" };

struct opts {
	enum workload wl;
	uint32_t size;		// Bytes per descriptor
	uint32_t descs;		// Most descriptors per chain
	uint32_t windows;	// Data windows per thread
	uint32_t run;		// kv: writes per bank before moving on; l1: writes per core
	uint32_t banks;		// DRAM banks used
	double seconds;
	uint64_t span;		// Bytes of each bank used
	uint64_t src_bytes;
	bool verify;
	bool thp;
	bool quiet;
	bool trace;
	bool g4;		// 4G data windows
	bool xy;		// DMA_WRITE_XY: the engine retargets one data window
	uint64_t seed;
} o = {
	.wl = WL_SEQ, .size = 16384, .descs = 64, .windows = 8, .run = 1, .banks = 8,
	.seconds = 3.0, .span = 1ull << 30, .src_bytes = 64ull << 20, .thp = true, .seed = 1,
};

static uint64_t win_size = SZ_2M;	// Size of a data window

// One write as the workload sees it.
struct wr {
	uint64_t src;
	uint64_t addr;
	uint32_t size;
	uint16_t x, y;
};

struct win {
	uint32_t id;
	bool valid;
	uint16_t x, y;
	uint64_t base;
	uint64_t stamp;		// Chain that last used it
};

struct dev {
	int id;
	int fd;
	uint64_t iova;
	uint64_t src_cur;
	struct wr *wrs;
	struct tenstorrent_dma_desc *descs;
	struct tenstorrent_dma_desc_xy *descs_xy;
	uint32_t count;
	uint64_t bytes;
	struct win wins[MAXWIN];
	uint32_t work_tlb;
	uint64_t chain;
	// Generator state
	uint64_t i;
	uint64_t bank_cur[NBANKS];
	uint64_t core_cur;
	uint64_t rng;
	bool have_pending;
	struct wr pending;
};

static uint8_t *src;
static struct dev devs[MAXDEV];
static int ndevs;

static pthread_mutex_t st_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	uint64_t bytes, descs, chains, errors, verify_bad, verified, configs, cpu_ns;
	uint64_t err_by[4096];
	uint64_t *lat;
	size_t nlat, caplat;
} st;
static uint64_t t_end;

static uint64_t now_ns(clockid_t c)
{
	struct timespec ts;

	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t xorshift(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return *s = x;
}

static void bank_xy(unsigned int bank, uint16_t *x, uint16_t *y)
{
	*x = 17 + bank / 4;
	*y = 12 + 3 * (bank % 4);
}

// Tensix columns firmware reports enabled (telemetry tag 34). Harvested
// columns are renumbered to the highest translated X, and a write to one
// hangs the NoC, so only the first ncols columns are ever addressed.
static unsigned int ncols;

static void core_xy(unsigned int core, uint16_t *x, uint16_t *y)
{
	unsigned int col = core % ncols;

	*x = col < 7 ? 1 + col : 10 + (col - 7);
	*y = 2 + core / ncols;
}

// Next address for a write of size bytes at *cur within [0, span), never
// crossing a window boundary.
static uint64_t advance(uint64_t *cur, uint32_t size, uint64_t span)
{
	uint64_t a = *cur;

	if ((a & (win_size - 1)) + size > win_size)
		a = (a + win_size - 1) & ~(win_size - 1);
	if (a + size > span)
		a = 0;
	*cur = a + size;
	return a;
}

static void gen(struct dev *d, struct wr *out)
{
	uint32_t size = o.size;
	unsigned int bank;
	enum workload wl = o.wl;

	memset(out, 0, sizeof(*out));

	if (wl == WL_MIX) {
		// Mostly KV-like traffic with occasional big sequential writes
		// and core-local writes.
		uint64_t r = xorshift(&d->rng) % 100;

		wl = r < 70 ? WL_KV : r < 85 ? WL_SEQ : r < 95 ? WL_L1 : WL_SCATTER;
		if (wl == WL_SEQ)
			size = 1 << 20;
	}

	switch (wl) {
	case WL_SEQ:
		// Bulk load: fill one bank after another.
		bank = (d->i * size / o.span) % o.banks;
		bank_xy(bank, &out->x, &out->y);
		out->addr = advance(&d->bank_cur[bank], size, o.span);
		break;
	case WL_KV:
		// KV-cache-like: o.run writes to a bank, then the next bank;
		// each bank fills sequentially.
		bank = (d->i / o.run) % o.banks;
		bank_xy(bank, &out->x, &out->y);
		out->addr = advance(&d->bank_cur[bank], size, o.span);
		break;
	case WL_L1: {
		// Program-load-like: o.run writes to one Tensix L1, then the
		// next core.
		unsigned int core = (d->i / o.run) % (ncols * 10);

		if (size > L1_SPAN)
			size = L1_SPAN;
		core_xy(core, &out->x, &out->y);
		out->addr = L1_BASE + advance(&d->core_cur, size, L1_SPAN);
		break;
	}
	case WL_SCATTER: {
		// Random bank, random 2 MiB region, random size up to o.size.
		uint64_t r = xorshift(&d->rng);

		bank = r % o.banks;
		size = 64 + (r >> 8) % (o.size - 63);
		size &= ~3u;
		bank_xy(bank, &out->x, &out->y);
		out->addr = ((r >> 32) % (o.span / SZ_2M)) * SZ_2M + (((r >> 20) % (SZ_2M - size)) & ~3ull);
		break;
	}
	default:
		break;
	}

	if (d->src_cur + size > o.src_bytes)
		d->src_cur = 0;
	out->src = d->iova + d->src_cur;
	d->src_cur += (size + 63) & ~63u;
	out->size = size;
	d->i++;
}

// Fill one chain: stop at o.descs or when it would need one more region than
// there are data windows.
static void pack(struct dev *d)
{
	struct { uint64_t base; uint16_t x, y; } reg[MAXWIN];
	unsigned int nreg = 0;
	unsigned int r;

	d->count = 0;
	d->bytes = 0;

	while (d->count < o.descs) {
		struct wr *p = &d->pending;
		uint64_t base;

		if (!d->have_pending) {
			gen(d, p);
			d->have_pending = true;
		}

		base = p->addr & ~(win_size - 1);
		for (r = 0; r < nreg && !o.xy; r++)
			if (reg[r].base == base && reg[r].x == p->x && reg[r].y == p->y)
				break;

		if (o.xy)
			r = 0;	// Any number of regions
		else if (r == nreg) {
			if (nreg == o.windows)
				break;
			reg[nreg].base = base;
			reg[nreg].x = p->x;
			reg[nreg].y = p->y;
			nreg++;
		}

		d->wrs[d->count++] = *p;
		d->bytes += p->size;
		d->have_pending = false;
	}
}

// Point windows at the chain's regions and fill in its descriptors. A window
// already on a region is reused as it is; otherwise the window used longest
// ago is reconfigured. Returns the number of CONFIGURE_TLB calls.
static unsigned int bind(struct dev *d)
{
	unsigned int configs = 0;

	d->chain++;

	for (uint32_t i = 0; i < d->count; i++) {
		const struct wr *p = &d->wrs[i];
		uint64_t base = p->addr & ~(win_size - 1);
		struct win *w = NULL, *victim = NULL;

		for (uint32_t k = 0; k < o.windows; k++) {
			struct win *c = &d->wins[k];

			if (c->valid && c->base == base && c->x == p->x && c->y == p->y) {
				w = c;
				break;
			}
			if (c->stamp != d->chain && (!victim || c->stamp < victim->stamp))
				victim = c;
		}

		if (!w) {
			struct tenstorrent_configure_tlb cfg = { 0 };

			if (!victim)
				FATAL("dev%d: chain needs more windows than it has", d->id);
			w = victim;
			cfg.in.id = w->id;
			cfg.in.config.addr = base;
			cfg.in.config.x_end = p->x;
			cfg.in.config.y_end = p->y;
			cfg.in.config.static_vc = 1;	// As the posted stack programmed its windows
			if (ioctl(d->fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &cfg) != 0)
				FATAL("dev%d CONFIGURE_TLB %u: %s", d->id, w->id, strerror(errno));
			w->valid = true;
			w->base = base;
			w->x = p->x;
			w->y = p->y;
			configs++;
		}
		w->stamp = d->chain;

		d->descs[i] = (struct tenstorrent_dma_desc){
			.host_addr = p->src, .offset = p->addr - base, .size = p->size, .tlb_id = w->id,
		};
	}

	return configs;
}

static uint32_t noc_read32(int fd, uint16_t x, uint16_t y, uint64_t addr)
{
	struct tenstorrent_noc_io io = { .argsz = sizeof(io), .x = x, .y = y, .width = 4, .addr = addr };

	if (ioctl(fd, TENSTORRENT_IOCTL_NOC_READ, &io) != 0)
		FATAL("NOC_READ (%u,%u) 0x%llx: %s", x, y, (unsigned long long)addr, strerror(errno));
	return (uint32_t)io.value;
}

static uint32_t arc_read32(int fd, uint64_t addr)
{
	return noc_read32(fd, 8, 0, addr);
}

// Telemetry tag from the ARC tile's table, or fallback if it isn't there.
static uint32_t telemetry_tag(int fd, uint32_t tag, uint32_t fallback)
{
	uint32_t base = arc_read32(fd, 0x80030400 + 13 * 4);
	uint32_t data = arc_read32(fd, 0x80030400 + 12 * 4);
	uint32_t n;

	if (base == 0 || base == 0xffffffff)
		return fallback;
	n = arc_read32(fd, base + 4);
	if (n > 1024)
		return fallback;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t e = arc_read32(fd, base + 8 + i * 4);

		if ((e & 0xffff) == tag)
			return arc_read32(fd, data + (e >> 16) * 4);
	}
	return fallback;
}

static bool overlaps_later(const struct dev *d, uint32_t i, uint64_t addr)
{
	const struct wr *a = &d->wrs[i];

	for (uint32_t j = i + 1; j < d->count; j++) {
		const struct wr *b = &d->wrs[j];

		if (a->x == b->x && a->y == b->y && addr + 4 > b->addr && addr < b->addr + b->size)
			return true;
	}
	return false;
}

// Spot-check each write of a finished chain through NOC_READ, which doesn't
// use the chain's windows: its first and last words and a few in between.
static void verify(struct dev *d, uint64_t *verified, uint64_t *bad)
{
	for (uint32_t i = 0; i < d->count; i++) {
		const struct wr *p = &d->wrs[i];
		const uint8_t *want_base = src + (p->src - d->iova);
		uint32_t offs[6] = { 0, 4, (p->size / 2) & ~3u, (p->size / 3) & ~3u, (p->size - 8) & ~3u, (p->size - 4) & ~3u };

		for (unsigned int k = 0; k < 6; k++) {
			uint32_t off = offs[k];
			uint32_t want, got;

			if (off + 4 > p->size || ((p->addr + off) & 3))
				continue;
			if (overlaps_later(d, i, p->addr + off))
				continue;

			memcpy(&want, want_base + off, 4);
			got = noc_read32(d->fd, p->x, p->y, p->addr + off);
			(*verified)++;
			if (got != want) {
				if ((*bad)++ < 10)
					fprintf(stderr, "MISMATCH dev%d (%u,%u) 0x%llx+0x%x desc %u/%u size %u: want %08x got %08x\n",
						d->id, p->x, p->y, (unsigned long long)p->addr, off, i, d->count,
						p->size, want, got);
			}
		}
	}
}

static void *worker(void *arg)
{
	struct dev *d = arg;
	uint64_t bytes = 0, descs = 0, chains = 0, errors = 0, configs = 0, verified = 0, bad = 0;
	uint64_t err_by[4096] = { 0 };
	uint64_t cpu0 = now_ns(CLOCK_THREAD_CPUTIME_ID);
	uint64_t *lat = malloc((1 << 20) * sizeof(*lat));
	size_t nlat = 0;

	for (;;) {
		struct tenstorrent_dma_write args = { .argsz = sizeof(args) };
		uint64_t t0 = now_ns(CLOCK_MONOTONIC), t1;

		if (t0 >= t_end)
			break;

		// Timed from here, so the window configuration counts.
		pack(d);
		if (!o.xy)
			configs += bind(d);

		if (o.trace)
			for (uint32_t i = 0; i < d->count; i++)
				fprintf(stderr, "dev%d: (%u,%u) 0x%llx size %u src +0x%llx -> tlb %u +0x%llx\n", d->id,
					d->wrs[i].x, d->wrs[i].y, (unsigned long long)d->wrs[i].addr, d->wrs[i].size,
					(unsigned long long)(d->wrs[i].src - d->iova), d->descs[i].tlb_id,
					(unsigned long long)d->descs[i].offset);

		args.descs = (uintptr_t)d->descs;
		args.count = d->count;
		args.work_tlb = d->work_tlb;
		if (o.xy) {
			struct tenstorrent_dma_write_xy xy = {
				.argsz = sizeof(xy), .descs = (uintptr_t)d->descs_xy, .count = d->count,
				.data_tlb = d->wins[0].id, .work_tlb = d->work_tlb,
			};
			int r;

			for (uint32_t i = 0; i < d->count; i++)
				d->descs_xy[i] = (struct tenstorrent_dma_desc_xy){
					.host_addr = d->wrs[i].src, .noc_addr = d->wrs[i].addr,
					.size = d->wrs[i].size, .x = d->wrs[i].x, .y = d->wrs[i].y,
				};
			r = ioctl(d->fd, TENSTORRENT_IOCTL_DMA_WRITE_XY, &xy);
			configs += xy.retargets;
			if (r != 0) {
				err_by[errno < 4096 ? errno : 0]++;
				if (++errors > 100)
					break;
				continue;
			}
		} else if (ioctl(d->fd, TENSTORRENT_IOCTL_DMA_WRITE, &args) != 0) {
			err_by[errno < 4096 ? errno : 0]++;
			if (++errors > 100)
				break;
			continue;
		}
		t1 = now_ns(CLOCK_MONOTONIC);
		bytes += d->bytes;
		descs += d->count;
		chains++;
		if (nlat < (1 << 20))
			lat[nlat++] = t1 - t0;
		if (o.verify)
			verify(d, &verified, &bad);
	}

	pthread_mutex_lock(&st_lock);
	st.bytes += bytes;
	st.descs += descs;
	st.chains += chains;
	st.errors += errors;
	st.configs += configs;
	st.verified += verified;
	st.verify_bad += bad;
	for (int e = 0; e < 4096; e++)
		st.err_by[e] += err_by[e];
	for (size_t i = 0; i < nlat && st.nlat < st.caplat; i++)
		st.lat[st.nlat++] = lat[i];
	st.cpu_ns += now_ns(CLOCK_THREAD_CPUTIME_ID) - cpu0;
	pthread_mutex_unlock(&st_lock);
	free(lat);
	return NULL;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: dmabench [options]\n"
		"  -d LIST     device numbers, e.g. 0 or 0,1,2,3 (default 0); one thread each\n"
		"  -w NAME     workload: seq, kv, l1, scatter, mix (default seq)\n"
		"  -s BYTES    bytes per descriptor (default 16384)\n"
		"  -n COUNT    most descriptors per chain (default 64)\n"
		"  -W COUNT    data windows per thread, 1..%d (default 8, or the bank count with -G)\n"
		"  -G          4G data windows (seq, kv and scatter only)\n"
		"  -X          experiment: DMA_WRITE_XY, one data window retargeted by the engine\n"
		"  -r RUN      kv: writes per bank; l1: writes per core (default 1)\n"
		"  -b BANKS    DRAM banks to use, 1..8 (default 8)\n"
		"  -t SECONDS  run time (default 3)\n"
		"  -S MIB      source buffer size (default 64)\n"
		"  -v          verify by read-back\n"
		"  -H          no transparent huge pages for the source\n"
		"  -Q          print only the result line\n"
		"  -x          print every chain's descriptors before submitting it\n", MAXWIN);
	exit(2);
}

static uint32_t alloc_tlb(struct dev *d, uint64_t size)
{
	struct tenstorrent_allocate_tlb a = { .in.size = size };

	if (ioctl(d->fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &a) != 0)
		FATAL("dev%d ALLOCATE_TLB 0x%llx: %s", d->id, (unsigned long long)size, strerror(errno));
	return a.out.id;
}

int main(int argc, char **argv)
{
	int dev_ids[MAXDEV] = { 0 };
	pthread_t th[MAXDEV];
	bool windows_set = false;
	uint64_t t0, t1;
	int c;

	ndevs = 1;

	while ((c = getopt(argc, argv, "d:w:s:n:W:GXr:b:t:S:vHQx")) != -1) {
		switch (c) {
		case 'd': {
			char *tok, *save, *dup = strdup(optarg);

			ndevs = 0;
			for (tok = strtok_r(dup, ",", &save); tok && ndevs < MAXDEV; tok = strtok_r(NULL, ",", &save))
				dev_ids[ndevs++] = atoi(tok);
			free(dup);
			break;
		}
		case 'w': {
			unsigned int i;

			for (i = 0; i < sizeof(wl_names) / sizeof(*wl_names); i++)
				if (!strcmp(optarg, wl_names[i]))
					break;
			if (i == sizeof(wl_names) / sizeof(*wl_names))
				usage();
			o.wl = i;
			break;
		}
		case 's': o.size = strtoul(optarg, NULL, 0); break;
		case 'n': o.descs = strtoul(optarg, NULL, 0); break;
		case 'W': o.windows = strtoul(optarg, NULL, 0); windows_set = true; break;
		case 'G': o.g4 = true; break;
		case 'X': o.xy = true; break;
		case 'r': o.run = strtoul(optarg, NULL, 0); break;
		case 'b': o.banks = strtoul(optarg, NULL, 0); break;
		case 't': o.seconds = atof(optarg); break;
		case 'S': o.src_bytes = strtoull(optarg, NULL, 0) << 20; break;
		case 'v': o.verify = true; break;
		case 'H': o.thp = false; break;
		case 'Q': o.quiet = true; break;
		case 'x': o.trace = true; break;
		default: usage();
		}
	}

	if (o.banks == 0 || o.banks > NBANKS)
		usage();
	if (o.xy) {
		if (o.g4)
			usage();
		o.windows = 1;
	}
	if (o.g4) {
		// A bank's whole span sits in one 4G window.
		win_size = SZ_4G;
		if (!windows_set)
			o.windows = o.banks;
		if (o.wl == WL_L1 || o.wl == WL_MIX || o.windows < o.banks)
			usage();
	}
	if (o.size == 0 || o.size > win_size || o.size > o.span || o.size > o.src_bytes || o.descs == 0 ||
	    o.descs > TENSTORRENT_DMA_MAX_DESCS || o.windows == 0 || o.windows > MAXWIN || o.run == 0 ||
	    (o.wl == WL_SCATTER && (o.size < 128 || o.size > SZ_2M / 2)))
		usage();

	// Source: 2 MiB-aligned anonymous memory with a position-dependent
	// pattern, so a write from the wrong place is visible.
	src = mmap(NULL, o.src_bytes + SZ_2M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (src == MAP_FAILED)
		FATAL("mmap: %s", strerror(errno));
	src = (uint8_t *)(((uintptr_t)src + SZ_2M - 1) & ~(SZ_2M - 1));
	if (o.thp)
		madvise(src, o.src_bytes, MADV_HUGEPAGE);
	for (uint64_t i = 0; i < o.src_bytes; i += 8) {
		uint64_t v = (i + o.seed) * 0x9E3779B97F4A7C15ull;

		memcpy(src + i, &v, 8);
	}

	for (int i = 0; i < ndevs; i++) {
		struct dev *d = &devs[i];
		struct tenstorrent_pin_pages pin = { 0 };
		struct tenstorrent_get_device_info info = { .in.output_size_bytes = sizeof(info.out) };
		char path[64];

		d->id = dev_ids[i];
		d->rng = o.seed * 0x2545F4914F6CDD1Dull + d->id + 1;
		snprintf(path, sizeof(path), "/dev/tenstorrent/%d", d->id);
		d->fd = open(path, O_RDWR | O_CLOEXEC);
		if (d->fd < 0)
			FATAL("open %s: %s", path, strerror(errno));

		if (ioctl(d->fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info) != 0)
			FATAL("GET_DEVICE_INFO %s: %s", path, strerror(errno));
		if (!(info.out.flags & TENSTORRENT_DEVICE_INFO_DMA_WRITE))
			FATAL("dev%d: GET_DEVICE_INFO says DMA_WRITE is not available", d->id);

		pin.in.output_size_bytes = sizeof(pin.out);
		pin.in.virtual_address = (uintptr_t)src;
		pin.in.size = o.src_bytes;
		if (ioctl(d->fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin) != 0)
			FATAL("PIN_PAGES %s: %s", path, strerror(errno));
		d->iova = pin.out.physical_address;

		{
			unsigned int cols = __builtin_popcount(telemetry_tag(d->fd, 34, 0) & 0x3fff);
			unsigned int gddr = telemetry_tag(d->fd, 36, 0);

			if (cols == 0 || cols > MAXCOLS)
				FATAL("dev%d: can't tell which Tensix columns are enabled", d->id);
			if (gddr != 0xff)
				FATAL("dev%d: not all DRAM banks are enabled (0x%x)", d->id, gddr);
			if (ncols == 0 || cols < ncols)
				ncols = cols;
		}

		d->work_tlb = alloc_tlb(d, SZ_2M);
		for (uint32_t k = 0; k < o.windows; k++)
			d->wins[k].id = alloc_tlb(d, win_size);

		d->wrs = calloc(o.descs, sizeof(*d->wrs));
		d->descs = calloc(o.descs, sizeof(*d->descs));
		d->descs_xy = calloc(o.descs, sizeof(*d->descs_xy));
	}

	st.caplat = 1 << 22;
	st.lat = malloc(st.caplat * sizeof(*st.lat));

	t0 = now_ns(CLOCK_MONOTONIC);
	t_end = t0 + (uint64_t)(o.seconds * 1e9);

	for (int i = 0; i < ndevs; i++)
		pthread_create(&th[i], NULL, worker, &devs[i]);
	for (int i = 0; i < ndevs; i++)
		pthread_join(th[i], NULL);

	t1 = now_ns(CLOCK_MONOTONIC);

	{
		double secs = (t1 - t0) / 1e9;
		double p50 = 0, p99 = 0;

		if (st.nlat) {
			qsort(st.lat, st.nlat, sizeof(*st.lat), cmp_u64);
			p50 = st.lat[st.nlat / 2] / 1e3;
			p99 = st.lat[st.nlat * 99 / 100] / 1e3;
		}

		if (!o.quiet)
			printf("workload devs size descs_max windows run banks | GB/s MiB/s chain/s desc/s desc/chain cpu%% p50us p99us errors bad/verified cfg/chain\n");
		printf("%s%s %d %u %u %u %u %u | %.3f %.1f %.0f %.0f %.1f %.0f %.1f %.1f %llu %llu/%llu %.2f\n",
		       wl_names[o.wl], o.g4 ? "/4G" : o.xy ? "/XY" : "", ndevs, o.size, o.descs, o.windows, o.run, o.banks,
		       st.bytes / secs / 1e9, st.bytes / secs / (1 << 20), st.chains / secs, st.descs / secs,
		       st.chains ? (double)st.descs / st.chains : 0, 100.0 * st.cpu_ns / (t1 - t0), p50, p99,
		       (unsigned long long)st.errors, (unsigned long long)st.verify_bad,
		       (unsigned long long)st.verified, st.chains ? (double)st.configs / st.chains : 0);

		for (int e = 0; e < 4096; e++)
			if (st.err_by[e])
				printf("  errno %d (%s): %llu\n", e, strerror(e), (unsigned long long)st.err_by[e]);
	}

	return st.verify_bad || st.errors ? 1 : 0;
}
