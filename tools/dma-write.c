// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only
//
// Host-to-device DMA on Blackhole: the smallest complete use of
// TENSTORRENT_IOCTL_DMA_WRITE.
//
// It pins a buffer, points a TLB window at the destination, writes the buffer
// through that window with one DMA_WRITE, and reads the data back from the
// device with NOC_READ.
//
// Needs firmware that leaves HDMA channel 1 to the host; GET_DEVICE_INFO says
// whether the device can do DMA.
//
// To Compile:
//  gcc -Wall -o dma-write dma-write.c
//
// To Run:
//  ./dma-write <device> <x> <y> <address> [size]
//
// For example, to write 4 KiB to DRAM at (17, 12), as a Blackhole with NOC
// translation names it:
//  ./dma-write /dev/tenstorrent/0 17 12 0x10000000 4096
//
// [address, address + size) must not cross a 2 MiB boundary: one descriptor
// goes through one window, and this uses a 2 MiB window. size must be a
// multiple of 4, for the read-back.

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../ioctl.h"

#define FATAL(fmt, ...) do { fprintf(stderr, fmt "\n", ##__VA_ARGS__); exit(1); } while (0)

#define WINDOW_SIZE (1ull << 21)

static uint32_t noc_read32(int fd, uint16_t x, uint16_t y, uint64_t addr)
{
	struct tenstorrent_noc_io io = {
		.argsz = sizeof(io),
		.x = x,
		.y = y,
		.width = 4,
		.addr = addr,
	};

	if (ioctl(fd, TENSTORRENT_IOCTL_NOC_READ, &io) != 0)
		FATAL("NOC_READ at 0x%llx: %s", (unsigned long long)addr, strerror(errno));

	return (uint32_t)io.value;
}

static uint32_t allocate_window(int fd)
{
	struct tenstorrent_allocate_tlb tlb = { .in.size = WINDOW_SIZE };

	if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &tlb) != 0)
		FATAL("ALLOCATE_TLB: %s", strerror(errno));

	return tlb.out.id;
}

int main(int argc, char *argv[])
{
	struct tenstorrent_get_device_info info = { .in.output_size_bytes = sizeof(info.out) };
	struct tenstorrent_pin_pages pin = { 0 };
	struct tenstorrent_configure_tlb configure = { 0 };
	struct tenstorrent_dma_desc desc = { 0 };
	struct tenstorrent_dma_write write = { .argsz = sizeof(write) };
	uint32_t data_tlb, work_tlb;
	uint16_t x, y;
	uint64_t addr;
	uint32_t size = 4096;
	size_t page = sysconf(_SC_PAGESIZE);
	size_t alloc_size;
	uint32_t *buf;
	uint32_t i;
	int fd;

	if (argc < 5 || argc > 6)
		FATAL("Usage: %s <device> <x> <y> <address> [size]", argv[0]);

	x = strtoul(argv[2], NULL, 0);
	y = strtoul(argv[3], NULL, 0);
	addr = strtoull(argv[4], NULL, 0);
	if (argc == 6)
		size = strtoul(argv[5], NULL, 0);

	if (size == 0 || size % 4 != 0)
		FATAL("size must be a non-zero multiple of 4");

	if ((addr & (WINDOW_SIZE - 1)) + size > WINDOW_SIZE)
		FATAL("0x%llx + %u bytes crosses a 2 MiB boundary; that takes a second descriptor and window",
		      (unsigned long long)addr, size);

	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0)
		FATAL("open %s: %s", argv[1], strerror(errno));

	if (ioctl(fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info) != 0)
		FATAL("GET_DEVICE_INFO: %s", strerror(errno));
	if (!(info.out.flags & TENSTORRENT_DEVICE_INFO_DMA_WRITE))
		FATAL("This device can't do DMA_WRITE (old firmware or driver?)");

	// The source: pinned host memory, which the device reaches by IOVA.
	alloc_size = (size + page - 1) / page * page;
	buf = aligned_alloc(page, alloc_size);
	if (!buf)
		FATAL("aligned_alloc failed");

	for (i = 0; i < size / 4; i++)
		buf[i] = 0xD0A00000 ^ (i * 2654435761u);

	pin.in.output_size_bytes = sizeof(pin.out);
	pin.in.virtual_address = (uintptr_t)buf;
	pin.in.size = alloc_size;
	if (ioctl(fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin) != 0)
		FATAL("PIN_PAGES: %s", strerror(errno));

	// The destination: a window pointed at the 2 MiB of (x, y) that holds
	// addr. It needs no mmap; the engine writes through it, not the CPU.
	data_tlb = allocate_window(fd);
	configure.in.id = data_tlb;
	configure.in.config.addr = addr & ~(WINDOW_SIZE - 1);
	configure.in.config.x_end = x;
	configure.in.config.y_end = y;
	if (ioctl(fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &configure) != 0)
		FATAL("CONFIGURE_TLB: %s", strerror(errno));

	// One more window for the driver's own use during the call. It needs
	// no configuration.
	work_tlb = allocate_window(fd);

	// One descriptor: all of the buffer to addr's offset in the window.
	desc.host_addr = pin.out.physical_address;
	desc.offset = addr & (WINDOW_SIZE - 1);
	desc.size = size;
	desc.tlb_id = data_tlb;

	write.descs = (uintptr_t)&desc;
	write.count = 1;
	write.work_tlb = work_tlb;

	// Returns once the engine has issued every write.
	if (ioctl(fd, TENSTORRENT_IOCTL_DMA_WRITE, &write) != 0)
		FATAL("DMA_WRITE: %s", strerror(errno));

	for (i = 0; i < size / 4; i++) {
		uint32_t got = noc_read32(fd, x, y, addr + i * 4);

		if (got != buf[i])
			FATAL("Mismatch at 0x%llx: wrote 0x%08x, read 0x%08x",
			      (unsigned long long)(addr + i * 4), buf[i], got);
	}

	printf("Wrote %u bytes to (%u, %u) 0x%llx by DMA and read them back.\n",
	       size, x, y, (unsigned long long)addr);

	// The pinning and the windows go with the fd.
	close(fd);
	free(buf);
	return 0;
}
