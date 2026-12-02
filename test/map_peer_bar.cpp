// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Verify that mapping the same device (two different fds) is rejected.
// Verify that mapping two different chips is rejected.
// Verify mapping each BAR of the peer.
// Verify that a held window stays out of the pool until the mapping is removed.

#include <fstream>
#include <map>
#include <string>
#include <vector>
#include <cerrno>
#include <cstddef>
#include <cstdint>

#include <sys/ioctl.h>

#include "ioctl.h"

#include "util.h"
#include "test_failure.h"
#include "enumeration.h"
#include "devfd.h"
#include "tlbs.h"

namespace
{

struct PciBar
{
    std::uint64_t base;
    std::uint64_t size;
    bool memory;
    bool io;
    bool prefetch;
};

std::map<unsigned int, PciBar> QueryResources(const EnumeratedDevice &dev)
{
    std::ifstream resource(sysfs_dir_for_bdf(dev.location) + "/resource");

    // The contents of resource are undocumented. Each line represents
    // one resource with 3 hex numbers: physical start, physical end, flags.
    // Flags are in include/linux/ioport.h, but this is not in uapi.

    std::map<unsigned int, PciBar> resources;

    std::string line;
    unsigned resource_index = 0;
    while (std::getline(resource, line))
    {
        std::size_t endpos = 0;
        std::uint64_t start = std::stoull(line, &endpos, 16);
        line = line.substr(endpos);
        std::uint64_t end = std::stoull(line, &endpos, 16);
        line = line.substr(endpos);
        std::uint64_t flags = std::stoull(line, &endpos, 16);

        bool io = false;
        bool memory = false;

        const std::uint64_t resource_flags_type = 0x1F00;
        const std::uint64_t resource_flags_type_io = 0x100;
        const std::uint64_t resource_flags_type_memory = 0x200;
        const std::uint64_t resource_flags_prefetchable = 0x2000;

        switch (flags & resource_flags_type)
        {
            case resource_flags_type_io: io = true; break;
            case resource_flags_type_memory: memory = true; break;
        }

        if (io || memory)
        {
            bool prefetch = flags & resource_flags_prefetchable;

            resources[resource_index] = PciBar{start, end - start + 1, memory, io, prefetch};
        }

        resource_index++;
    }

    return resources;
}

void VerifyBasic(const EnumeratedDevice &d1, const EnumeratedDevice &d2,
                 const std::map<unsigned int, PciBar> &d2_bars)
{
    for (const auto &bar : d2_bars)
    {
        if (bar.second.memory)
        {
            DevFd fd1(d1.path);
            DevFd fd2(d2.path);

            struct tenstorrent_map_peer_bar map_peer_bar;
            zero(&map_peer_bar);

            // Cap to the largest page-aligned size the u32 ABI field can hold.
            uint32_t size = std::min(bar.second.size, (uint64_t)0xFFFFF000);

            map_peer_bar.in.peer_fd = fd2.get();
            map_peer_bar.in.peer_bar_index = bar.first;
            map_peer_bar.in.peer_bar_offset = 0;
            map_peer_bar.in.peer_bar_length = size;

            if (ioctl(fd1.get(), TENSTORRENT_IOCTL_MAP_PEER_BAR, &map_peer_bar) != 0)
                THROW_TEST_FAILURE("MAP_PEER_BAR failed.");
        }
    }
}

void VerifySameDeviceRejected(const EnumeratedDevice &d1, const EnumeratedDevice &d2)
{
    DevFd fd1(d1.path);
    DevFd fd2(d2.path);

    struct tenstorrent_map_peer_bar map_peer_bar;
    zero(&map_peer_bar);

    map_peer_bar.in.peer_fd = fd2.get();
    map_peer_bar.in.peer_bar_index = 0;
    map_peer_bar.in.peer_bar_offset = 0;
    map_peer_bar.in.peer_bar_length = page_size();

    if (ioctl(fd1.get(), TENSTORRENT_IOCTL_MAP_PEER_BAR, &map_peer_bar) != -1)
        THROW_TEST_FAILURE("MAP_PEER_BAR succeeded with two fds for the same device.");
}

void VerifyDifferentChipRejected(const EnumeratedDevice &d1, const EnumeratedDevice &d2)
{
    DevFd fd1(d1.path);
    DevFd fd2(d2.path);

    struct tenstorrent_map_peer_bar map_peer_bar;
    zero(&map_peer_bar);

    map_peer_bar.in.peer_fd = fd2.get();
    map_peer_bar.in.peer_bar_index = 0;
    map_peer_bar.in.peer_bar_offset = 0;
    map_peer_bar.in.peer_bar_length = page_size();

    if (ioctl(fd1.get(), TENSTORRENT_IOCTL_MAP_PEER_BAR, &map_peer_bar) != -1)
        THROW_TEST_FAILURE("MAP_PEER_BAR succeeded on two different chips.");
}

std::uint16_t DeviceId(const EnumeratedDevice &dev)
{
    return std::stoul(read_file(sysfs_dir_for_bdf(dev.location) + "/device"), nullptr, 16);
}

int MapHeld(int fd, int peer_fd, std::uint32_t bar_offset, std::uint64_t *dma_address)
{
    tenstorrent_map_peer_bar map{};
    map.in.peer_fd = peer_fd;
    map.in.peer_bar_index = 0;
    map.in.peer_bar_offset = bar_offset;
    map.in.peer_bar_length = page_size();
    map.in.flags = TENSTORRENT_MAP_PEER_BAR_HOLD_TLB;

    errno = 0;
    int ret = ioctl(fd, TENSTORRENT_IOCTL_MAP_PEER_BAR, &map);
    *dma_address = map.out.dma_address;
    return ret;
}

int Unmap(int fd, std::uint64_t dma_address)
{
    tenstorrent_unmap_peer_bar unmap{};
    unmap.argsz = sizeof(unmap);
    unmap.dma_address = dma_address;

    errno = 0;
    return ioctl(fd, TENSTORRENT_IOCTL_UNMAP_PEER_BAR, &unmap);
}

bool Allocate2M(int fd, std::vector<std::uint32_t> &ids)
{
    tenstorrent_allocate_tlb alloc{};
    alloc.in.size = TWO_MEG;
    if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &alloc) != 0)
        return false;
    ids.push_back(alloc.out.id);
    return true;
}

void Free(int fd, std::uint32_t id)
{
    tenstorrent_free_tlb free_tlb{};
    free_tlb.in.id = id;
    ioctl(fd, TENSTORRENT_IOCTL_FREE_TLB, &free_tlb);
}

// A held window must belong to peer_fd: holding is refused for a range no window of peer_fd covers.
void VerifyHoldRequiresOwnedWindow(const EnumeratedDevice &d1, const EnumeratedDevice &d2)
{
    DevFd fd1(d1.path);
    DevFd fd2(d2.path);

    std::uint64_t dma_address = 0;
    if (MapHeld(fd1.get(), fd2.get(), 0, &dma_address) != -1 || errno != EPERM)
        THROW_TEST_FAILURE("MAP_PEER_BAR held a window peer_fd does not own.");
}

void VerifyUnmapRejectsUnknownAddress(const EnumeratedDevice &d1)
{
    DevFd fd1(d1.path);

    if (Unmap(fd1.get(), 0) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("UNMAP_PEER_BAR accepted an address this fd never mapped.");
}

// Observed through the pool: with every 2M window of the peer allocated, a held window freed by its owner must not
// become allocatable again until the mapping is removed. Blackhole only, where 2M window id sits at id * 2M in BAR0.
void VerifyHeldWindowSurvivesFree(const EnumeratedDevice &d1, const EnumeratedDevice &d2)
{
    DevFd fd1(d1.path);
    DevFd fd2(d2.path);

    std::vector<std::uint32_t> ids;
    while (Allocate2M(fd2.get(), ids)) {
    }
    if (ids.empty())
        THROW_TEST_FAILURE("Could not allocate any 2M TLB window on the peer.");

    auto free_all = [&]() {
        for (std::uint32_t id : ids)
            Free(fd2.get(), id);
    };

    const std::uint32_t held_id = ids.back();
    ids.pop_back();

    std::uint64_t dma_address = 0;
    if (MapHeld(fd1.get(), fd2.get(), held_id * TWO_MEG, &dma_address) != 0) {
        Free(fd2.get(), held_id);
        free_all();
        THROW_TEST_FAILURE("MAP_PEER_BAR failed to hold a window the peer owns.");
    }
    Free(fd2.get(), held_id);

    if (Allocate2M(fd2.get(), ids)) {
        free_all();
        THROW_TEST_FAILURE("Held window returned to the pool after FREE_TLB.");
    }

    if (Unmap(fd1.get(), dma_address) != 0) {
        free_all();
        THROW_TEST_FAILURE("UNMAP_PEER_BAR failed on a live mapping.");
    }

    if (!Allocate2M(fd2.get(), ids)) {
        free_all();
        THROW_TEST_FAILURE("Window not reusable after UNMAP_PEER_BAR.");
    }

    free_all();
}

}

void TestMapPeerBar(const EnumeratedDevice &d1, const EnumeratedDevice &d2)
{
    if (d1.location == d2.location)
    {
        VerifySameDeviceRejected(d1, d2);
    }
    else if (DeviceId(d1) != DeviceId(d2))
    {
        VerifyDifferentChipRejected(d1, d2);
    }
    else
    {
        auto d2_bars = QueryResources(d2);

        VerifyBasic(d1, d2, d2_bars);
        VerifyHoldRequiresOwnedWindow(d1, d2);
        VerifyUnmapRejectsUnknownAddress(d1);
        if (d2.type == Blackhole)
            VerifyHeldWindowSurvivesFree(d1, d2);
    }
}
