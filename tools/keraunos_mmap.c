// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only
//
// Standalone regression probe for Keraunos PCIe BAR/TLB/DMA mmap offsets.
//
// To compile:
//   gcc -Wall -Wextra -O2 -I. tools/keraunos_mmap.c -o keraunos-mmap-regression

#define _FILE_OFFSET_BITS 64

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
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ioctl.h"

#define DEVICE_PATH "/dev/tenstorrent/0"
#define DEBUGFS_ROOT "/sys/kernel/debug"
#define DEBUGFS_MAPPINGS "/sys/kernel/debug/tenstorrent/0/mappings"
#define MMAP2_LIMIT (UINT64_C(1) << 44)
#define TLB_WINDOW_SIZE (UINT64_C(16) << 20)
#define TLB_WINDOW_SHIFT 24

struct region_interval {
	const char *name;
	uint64_t base;
	uint64_t size;
};

static int parse_gib_arg(const char *arg, uint64_t *out_bytes)
{
	char *end = NULL;
	unsigned long long gib;

	if (!arg || !*arg || arg[0] == '-')
		return -1;

	errno = 0;
	gib = strtoull(arg, &end, 10);
	if (errno || !end || *end != '\0' || gib == 0 || gib > (UINT64_MAX >> 30))
		return -1;

	*out_bytes = (uint64_t)gib << 30;
	return 0;
}

static int ensure_debugfs(void)
{
	struct stat st;

	if (stat(DEBUGFS_MAPPINGS, &st) == 0 && access(DEBUGFS_MAPPINGS, R_OK) == 0)
		return 1;

	if (mount("debugfs", DEBUGFS_ROOT, "debugfs", 0, NULL) != 0 && errno != EBUSY)
		return 0;

	return stat(DEBUGFS_MAPPINGS, &st) == 0 && access(DEBUGFS_MAPPINGS, R_OK) == 0;
}

static int check_proc_maps(const char *name, void *addr, size_t len,
			   uint64_t req_offset, int check_offset, uint64_t expected_offset)
{
	FILE *maps;
	char line[512];
	int found = 0;
	int failed = 1;

	maps = fopen("/proc/self/maps", "r");
	if (!maps) {
		fprintf(stderr, "FAIL %s: open /proc/self/maps: %s\n", name, strerror(errno));
		return 1;
	}

	while (fgets(line, sizeof(line), maps)) {
		uintptr_t start, end;
		uint64_t actual;

		if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %*s %" SCNx64,
			   &start, &end, &actual) == 3 && start == (uintptr_t)addr) {
			uint64_t mapped_len = (uint64_t)(end - start);

			found = 1;
			if (mapped_len != (uint64_t)len) {
				fprintf(stderr,
					"FAIL %s: mapped len 0x%" PRIx64 " != expected 0x%zx\n",
					name, mapped_len, len);
				failed = 1;
			} else if (check_offset && actual != expected_offset) {
				fprintf(stderr,
					"FAIL %s: req=0x%" PRIx64 " actual=0x%" PRIx64
					" expected=0x%" PRIx64 "\n",
					name, req_offset, actual, expected_offset);
				failed = 1;
			} else {
				printf("PASS %s: req=0x%" PRIx64 " actual=0x%" PRIx64
				       " len=0x%zx\n",
				       name, req_offset, actual, len);
				failed = 0;
			}
			break;
		}
	}

	fclose(maps);

	if (!found) {
		fprintf(stderr, "FAIL %s: VMA %p not found in /proc/self/maps\n", name, addr);
		return 1;
	}

	return failed;
}

static int check_debugfs_record(const char *name, const char *needle)
{
	FILE *fp;
	char line[512];
	char pid_prefix[32];
	int matched = 0;

	fp = fopen(DEBUGFS_MAPPINGS, "r");
	if (!fp) {
		fprintf(stderr, "FAIL %s: open %s: %s\n", name, DEBUGFS_MAPPINGS, strerror(errno));
		return 1;
	}

	snprintf(pid_prefix, sizeof(pid_prefix), "%d ", (int)getpid());
	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, pid_prefix, strlen(pid_prefix)) == 0 &&
		    strstr(line, needle) != NULL) {
			matched = 1;
			break;
		}
	}
	fclose(fp);

	if (!matched) {
		fprintf(stderr, "FAIL %s: debugfs missing expected record '%s'\n", name, needle);
		return 1;
	}

	return 0;
}

static int check_bar_mapping(int fd, const char *name, uint64_t mmap_offset,
			     size_t len, unsigned int bar_index, const char *cache_mode,
			     uint64_t expected_bar_offset, int have_debugfs)
{
	void *addr;
	int failed;

	addr = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mmap_offset);
	if (addr == MAP_FAILED) {
		fprintf(stderr, "FAIL %s: mmap(offset=0x%" PRIx64 ", len=0x%zx): %s\n",
			name, mmap_offset, len, strerror(errno));
		return 1;
	}

	failed = check_proc_maps(name, addr, len, mmap_offset, 1, expected_bar_offset);
	if (!failed && have_debugfs) {
		char needle[128];

		snprintf(needle, sizeof(needle),
			 "BAR%u %-2s (offset=0x%" PRIx64 ", size=0x%zx)",
			 bar_index, cache_mode, expected_bar_offset, len);
		failed |= check_debugfs_record(name, needle);
	}

	if (munmap(addr, len) != 0) {
		fprintf(stderr, "FAIL %s: munmap: %s\n", name, strerror(errno));
		failed = 1;
	}

	return failed;
}

static int check_tlb_mapping(int fd, const char *name, uint64_t mmap_offset,
			     size_t len, uint32_t tlb_id, const char *cache_mode,
			     uint64_t expected_bar_offset, int have_debugfs)
{
	void *addr;
	int failed;

	addr = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mmap_offset);
	if (addr == MAP_FAILED) {
		fprintf(stderr, "FAIL %s: mmap(offset=0x%" PRIx64 ", len=0x%zx): %s\n",
			name, mmap_offset, len, strerror(errno));
		return 1;
	}

	failed = check_proc_maps(name, addr, len, mmap_offset, 1, expected_bar_offset);
	if (!failed && have_debugfs) {
		char needle[128];

		snprintf(needle, sizeof(needle),
			 "ID: %-3u %-2s -> BAR0 + 0x%" PRIx64 " (size=0x%" PRIx64 ")",
			 tlb_id, cache_mode, expected_bar_offset, TLB_WINDOW_SIZE);
		failed |= check_debugfs_record(name, needle);
	}

	if (munmap(addr, len) != 0) {
		fprintf(stderr, "FAIL %s: munmap: %s\n", name, strerror(errno));
		failed = 1;
	}

	return failed;
}

static int check_interval_bounds(const struct region_interval *r, size_t page_size, int check_limit)
{
	if (r->size == 0) {
		fprintf(stderr, "FAIL %s: zero mapping size\n", r->name);
		return 1;
	}
	if ((r->base % page_size) != 0 || (r->size % page_size) != 0) {
		fprintf(stderr, "FAIL %s: unaligned base=0x%" PRIx64 " size=0x%" PRIx64 "\n",
			r->name, r->base, r->size);
		return 1;
	}
	if (r->size > UINT64_MAX - r->base) {
		fprintf(stderr, "FAIL %s: interval overflow base=0x%" PRIx64 " size=0x%" PRIx64 "\n",
			r->name, r->base, r->size);
		return 1;
	}
	if (check_limit && r->base + r->size > MMAP2_LIMIT) {
		fprintf(stderr, "FAIL %s: end 0x%" PRIx64 " exceeds 2^44 limit\n",
			r->name, r->base + r->size);
		return 1;
	}
	return 0;
}

static int check_pairwise_disjoint(const struct region_interval *regions, size_t count)
{
	size_t i, j;
	int failed = 0;

	for (i = 0; i < count; i++) {
		uint64_t end_i = regions[i].base + regions[i].size;

		for (j = i + 1; j < count; j++) {
			uint64_t end_j = regions[j].base + regions[j].size;

			if (regions[i].base < end_j && regions[j].base < end_i) {
				fprintf(stderr,
					"FAIL overlap: %s [0x%" PRIx64 ", 0x%" PRIx64 ") overlaps "
					"%s [0x%" PRIx64 ", 0x%" PRIx64 ")\n",
					regions[i].name, regions[i].base, end_i,
					regions[j].name, regions[j].base, end_j);
				failed = 1;
			}
		}
	}

	return failed;
}

static const char *mapping_id_name(uint32_t id)
{
	switch (id) {
	case TENSTORRENT_MAPPING_RESOURCE0_UC:
		return "BAR0_UC";
	case TENSTORRENT_MAPPING_RESOURCE0_WC:
		return "BAR0_WC";
	case TENSTORRENT_MAPPING_RESOURCE1_UC:
		return "BAR2_UC";
	case TENSTORRENT_MAPPING_RESOURCE1_WC:
		return "BAR2_WC";
	case TENSTORRENT_MAPPING_RESOURCE2_UC:
		return "BAR4_UC";
	case TENSTORRENT_MAPPING_RESOURCE2_WC:
		return "BAR4_WC";
	default:
		return "UNKNOWN";
	}
}

int main(int argc, char **argv)
{
	uint64_t expected_bar4_size;
	long page_size_l;
	size_t page_size;
	int fd;
	int have_debugfs;
	int failed = 0;
	struct {
		struct tenstorrent_query_mappings query;
		struct tenstorrent_mapping mappings[8];
	} q;
	struct region_interval regions[12];
	size_t region_count = 0;
	int have_bar0_uc = 0, have_bar0_wc = 0;
	int have_bar4_uc = 0, have_bar4_wc = 0;
	uint64_t bar0_uc = 0, bar0_wc = 0, bar0_size = 0;
	uint64_t bar4_uc = 0, bar4_wc = 0, bar4_size = 0;
	struct tenstorrent_allocate_tlb tlb;
	struct tenstorrent_free_tlb free_tlb;
	struct tenstorrent_allocate_dma_buf dma;
	uint64_t expected_tlb_offset;
	int tlb_allocated = 0;
	size_t i;

	if (argc != 2 || parse_gib_arg(argv[1], &expected_bar4_size) != 0) {
		fprintf(stderr, "Usage: %s <expected_bar4_gib>\n", argv[0]);
		return 2;
	}

	page_size_l = sysconf(_SC_PAGESIZE);
	if (page_size_l <= 0) {
		fprintf(stderr, "Failed to query page size\n");
		return 2;
	}
	page_size = (size_t)page_size_l;

	fd = open(DEVICE_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "Failed to open %s: %s\n", DEVICE_PATH, strerror(errno));
		return 2;
	}

	have_debugfs = ensure_debugfs();
	printf("Debugfs mapping verification: %s\n",
	       have_debugfs ? "enabled" : "unavailable (skipped)");

	memset(&q, 0, sizeof(q));
	q.query.in.output_mapping_count = 8;
	if (ioctl(fd, TENSTORRENT_IOCTL_QUERY_MAPPINGS, &q.query) != 0) {
		fprintf(stderr, "QUERY_MAPPINGS failed: %s\n", strerror(errno));
		close(fd);
		return 2;
	}

	for (i = 0; i < 8; i++) {
		const struct tenstorrent_mapping *m = &q.mappings[i];

		if (m->mapping_id == TENSTORRENT_MAPPING_UNUSED)
			continue;

		regions[region_count].name = mapping_id_name(m->mapping_id);
		regions[region_count].base = m->mapping_base;
		regions[region_count].size = m->mapping_size;
		failed |= check_interval_bounds(&regions[region_count], page_size, 1);
		region_count++;

		switch (m->mapping_id) {
		case TENSTORRENT_MAPPING_RESOURCE0_UC:
			have_bar0_uc = 1;
			bar0_uc = m->mapping_base;
			bar0_size = m->mapping_size;
			if (bar0_uc != 0) {
				fprintf(stderr, "FAIL BAR0_UC: base 0x%" PRIx64 " != 0\n", bar0_uc);
				failed = 1;
			}
			break;
		case TENSTORRENT_MAPPING_RESOURCE0_WC:
			have_bar0_wc = 1;
			bar0_wc = m->mapping_base;
			if (have_bar0_uc && m->mapping_size != bar0_size) {
				fprintf(stderr, "FAIL BAR0_WC: size mismatch\n");
				failed = 1;
			}
			break;
		case TENSTORRENT_MAPPING_RESOURCE2_UC:
			have_bar4_uc = 1;
			bar4_uc = m->mapping_base;
			bar4_size = m->mapping_size;
			if (m->mapping_size != expected_bar4_size) {
				fprintf(stderr,
					"FAIL BAR4_UC: size 0x%" PRIx64 " != expected 0x%" PRIx64 "\n",
					(uint64_t)m->mapping_size, expected_bar4_size);
				failed = 1;
			}
			break;
		case TENSTORRENT_MAPPING_RESOURCE2_WC:
			have_bar4_wc = 1;
			bar4_wc = m->mapping_base;
			if (m->mapping_size != expected_bar4_size) {
				fprintf(stderr,
					"FAIL BAR4_WC: size 0x%" PRIx64 " != expected 0x%" PRIx64 "\n",
					(uint64_t)m->mapping_size, expected_bar4_size);
				failed = 1;
			}
			break;
		default:
			break;
		}
	}

	if (!have_bar0_uc || !have_bar0_wc || !have_bar4_uc || !have_bar4_wc) {
		fprintf(stderr, "FAIL QUERY_MAPPINGS: missing required BAR0/BAR4 mappings\n");
		close(fd);
		return 1;
	}

	memset(&tlb, 0, sizeof(tlb));
	tlb.in.size = TLB_WINDOW_SIZE;
	if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &tlb) != 0) {
		fprintf(stderr, "ALLOCATE_TLB failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	tlb_allocated = 1;
	expected_tlb_offset = (uint64_t)tlb.out.id << TLB_WINDOW_SHIFT;

	regions[region_count].name = "TLB_UC";
	regions[region_count].base = tlb.out.mmap_offset_uc;
	regions[region_count].size = TLB_WINDOW_SIZE;
	failed |= check_interval_bounds(&regions[region_count], page_size, 1);
	region_count++;

	regions[region_count].name = "TLB_WC";
	regions[region_count].base = tlb.out.mmap_offset_wc;
	regions[region_count].size = TLB_WINDOW_SIZE;
	failed |= check_interval_bounds(&regions[region_count], page_size, 1);
	region_count++;

	memset(&dma, 0, sizeof(dma));
	dma.in.requested_size = (uint32_t)page_size;
	dma.in.buf_index = 0;
	dma.in.flags = 0;
	if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &dma) != 0) {
		fprintf(stderr, "FAIL ALLOCATE_DMA_BUF: %s\n", strerror(errno));
		failed = 1;
	} else {
		void *dma_addr;

		regions[region_count].name = "DMA_BUF";
		regions[region_count].base = dma.out.mapping_offset;
		regions[region_count].size = dma.out.size;
		failed |= check_interval_bounds(&regions[region_count], page_size, 1);
		region_count++;

		dma_addr = mmap(NULL, dma.out.size, PROT_READ | PROT_WRITE, MAP_SHARED,
				fd, (off_t)dma.out.mapping_offset);
		if (dma_addr == MAP_FAILED) {
			fprintf(stderr, "FAIL DMA_BUF: mmap(offset=0x%" PRIx64 "): %s\n",
				(uint64_t)dma.out.mapping_offset, strerror(errno));
			failed = 1;
		} else {
			failed |= check_proc_maps("DMA_BUF", dma_addr, dma.out.size,
						  dma.out.mapping_offset, 0, 0);
			if (munmap(dma_addr, dma.out.size) != 0) {
				fprintf(stderr, "FAIL DMA_BUF: munmap: %s\n", strerror(errno));
				failed = 1;
			}
		}
	}

	failed |= check_pairwise_disjoint(regions, region_count);

	failed |= check_bar_mapping(fd, "BAR0 UC @0", bar0_uc, page_size,
				    0, "UC", 0, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR0 UC @page", bar0_uc + page_size, page_size,
				    0, "UC", page_size, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR0 UC @last", bar0_uc + bar0_size - page_size,
				    page_size, 0, "UC", bar0_size - page_size, have_debugfs);

	failed |= check_bar_mapping(fd, "BAR0 WC @0", bar0_wc, page_size,
				    0, "WC", 0, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR0 WC @page", bar0_wc + page_size, page_size,
				    0, "WC", page_size, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR0 WC @last", bar0_wc + bar0_size - page_size,
				    page_size, 0, "WC", bar0_size - page_size, have_debugfs);

	failed |= check_bar_mapping(fd, "BAR4 UC @0", bar4_uc, page_size,
				    4, "UC", 0, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR4 UC @page", bar4_uc + page_size, page_size,
				    4, "UC", page_size, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR4 UC @last", bar4_uc + bar4_size - page_size,
				    page_size, 4, "UC", bar4_size - page_size, have_debugfs);

	failed |= check_bar_mapping(fd, "BAR4 WC @0", bar4_wc, page_size,
				    4, "WC", 0, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR4 WC @page", bar4_wc + page_size, page_size,
				    4, "WC", page_size, have_debugfs);
	failed |= check_bar_mapping(fd, "BAR4 WC @last", bar4_wc + bar4_size - page_size,
				    page_size, 4, "WC", bar4_size - page_size, have_debugfs);

	failed |= check_tlb_mapping(fd, "TLB UC @page", tlb.out.mmap_offset_uc, page_size,
				    tlb.out.id, "UC", expected_tlb_offset, have_debugfs);
	failed |= check_tlb_mapping(fd, "TLB UC @16MiB", tlb.out.mmap_offset_uc, TLB_WINDOW_SIZE,
				    tlb.out.id, "UC", expected_tlb_offset, have_debugfs);
	failed |= check_tlb_mapping(fd, "TLB WC @page", tlb.out.mmap_offset_wc, page_size,
				    tlb.out.id, "WC", expected_tlb_offset, have_debugfs);
	failed |= check_tlb_mapping(fd, "TLB WC @16MiB", tlb.out.mmap_offset_wc, TLB_WINDOW_SIZE,
				    tlb.out.id, "WC", expected_tlb_offset, have_debugfs);

	if (tlb_allocated) {
		memset(&free_tlb, 0, sizeof(free_tlb));
		free_tlb.in.id = tlb.out.id;
		if (ioctl(fd, TENSTORRENT_IOCTL_FREE_TLB, &free_tlb) != 0) {
			fprintf(stderr, "FAIL FREE_TLB: %s\n", strerror(errno));
			failed = 1;
		}
	}

	close(fd);
	return failed ? 1 : 0;
}
