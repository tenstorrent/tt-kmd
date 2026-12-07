// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests for TENSTORRENT_IOCTL_GET_MSI_TARGET.
//
// Verify that it fails with EINVAL for a wrong argsz, non-zero flags and a
// vector the device wasn't granted, and with EOPNOTSUPP without MSI.
// Verify on x86 that the address is in the MSI range 0xFEEx_xxxx.
// Verify on Blackhole that writing the data to the address through the PCIe
// tile, as a core on the device would, raises exactly that vector's
// interrupt, once per write, for every vector the device was granted.

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "test_failure.h"
#include "util.h"

namespace
{

using namespace std::chrono_literals;

constexpr unsigned int MSI_WRITES = 5;
constexpr auto MSI_LATENCY = 1000ms;

// Returns 0 or -errno.
int get_msi_target(int fd, tenstorrent_get_msi_target &target)
{
    if (ioctl(fd, TENSTORRENT_IOCTL_GET_MSI_TARGET, &target) != 0)
        return -errno;
    return 0;
}

tenstorrent_get_msi_target make_request(uint32_t vector)
{
    tenstorrent_get_msi_target t{};
    t.argsz = sizeof(t);
    t.vector = vector;
    return t;
}

void expect_result(int got, int want, const std::string &what)
{
    if (got != want)
        THROW_TEST_FAILURE("GET_MSI_TARGET " + what + ": got " + std::to_string(got) + ", expected " +
                           std::to_string(want));
}

void VerifyMsiTargetRejected(const EnumeratedDevice &dev, unsigned int vectors)
{
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    tenstorrent_get_msi_target t;

    t = make_request(0);
    t.argsz = sizeof(t) - 1;
    expect_result(get_msi_target(fd, t), -EINVAL, "with a wrong argsz");

    t = make_request(0);
    t.flags = 1;
    expect_result(get_msi_target(fd, t), -EINVAL, "with non-zero flags");

    t = make_request(vectors);
    expect_result(get_msi_target(fd, t), -EINVAL, "for a vector past those granted");
}

void VerifyMsiAddressRange(const EnumeratedDevice &dev, unsigned int vectors)
{
#if defined(__x86_64__) || defined(__i386__)
    DevFd dev_fd(dev.path);

    for (unsigned int v = 0; v < vectors; v++) {
        auto t = make_request(v);
        expect_result(get_msi_target(dev_fd.get(), t), 0, "for vector " + std::to_string(v));
        if ((t.address >> 20) != 0xFEE)
            THROW_TEST_FAILURE("GET_MSI_TARGET returned an address outside x86's MSI range");
    }
#endif
}

// The NOC0 coordinates of the PCIe tile the host reaches the chip through,
// from its NOC_ID register in BAR0, as the driver finds them.
void blackhole_pcie_tile(const EnumeratedDevice &dev, uint16_t &x, uint16_t &y)
{
    static constexpr uint64_t BAR0_UC_OFFSET = 0; // As in tlbs.cpp: avoids a QUERY_MAPPINGS.
    static constexpr size_t BAR0_SIZE = 1 << 29;
    static constexpr uint64_t NOC_ID_BAR0_OFFSET = 0x1FD04044;

    DevFd dev_fd(dev.path);
    void *mem = mmap(nullptr, BAR0_SIZE, PROT_READ, MAP_SHARED, dev_fd.get(), BAR0_UC_OFFSET);
    if (mem == MAP_FAILED)
        throw_system_error("mmap of BAR0 failed");

    uint32_t noc_id = *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(mem) + NOC_ID_BAR0_OFFSET);
    munmap(mem, BAR0_SIZE);

    x = noc_id & 0x3F;
    y = (noc_id >> 6) & 0x3F;
}

void noc_write32(int fd, uint16_t x, uint16_t y, uint64_t addr, uint32_t value)
{
    tenstorrent_noc_io w{};
    w.argsz = sizeof(w);
    w.x = x;
    w.y = y;
    w.noc = 0;
    w.width = 4;
    w.addr = addr;
    w.value = value;

    if (ioctl(fd, TENSTORRENT_IOCTL_NOC_WRITE, &w) != 0)
        throw_system_error("NOC_WRITE to the PCIe tile failed");
}

// Whether irq takes an interrupt within MSI_LATENCY of when it had before.
bool interrupt_follows(unsigned int irq, unsigned long long before)
{
    auto deadline = std::chrono::steady_clock::now() + MSI_LATENCY;

    while (interrupt_count(irq) == before) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(1ms);
    }

    return true;
}

void VerifyMsiTargetRaisesInterrupt(const EnumeratedDevice &dev, const std::vector<unsigned int> &irqs)
{
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    uint16_t x, y;

    blackhole_pcie_tile(dev, x, y);

    for (unsigned int v = 0; v < irqs.size(); v++) {
        auto t = make_request(v);
        expect_result(get_msi_target(fd, t), 0, "for vector " + std::to_string(v));

        // One write at a time: the CPU keeps one interrupt pending per
        // vector, so MSIs that come before it is handled merge.
        for (unsigned int i = 0; i < MSI_WRITES; i++) {
            unsigned long long before = interrupt_count(irqs[v]);
            noc_write32(fd, x, y, t.address, t.data);

            if (!interrupt_follows(irqs[v], before))
                THROW_TEST_FAILURE("GET_MSI_TARGET: writing vector " + std::to_string(v) + "'s data to its address" +
                                   " through the PCIe tile at (" + std::to_string(x) + ", " + std::to_string(y) +
                                   ") raised no interrupt, write " + std::to_string(i + 1));
        }
    }
}

} // namespace

void TestMsiTarget(const EnumeratedDevice &dev)
{
    std::vector<unsigned int> irqs = msi_irqs(dev.location);

    if (irqs.empty()) {
        DevFd dev_fd(dev.path);
        auto t = make_request(0);
        expect_result(get_msi_target(dev_fd.get(), t), -EOPNOTSUPP, "without MSI");
        return;
    }

    VerifyMsiTargetRejected(dev, irqs.size());
    VerifyMsiAddressRange(dev, irqs.size());

    // A core on the chip reaches host memory through the PCIe tile.
    if (dev.type == Blackhole)
        VerifyMsiTargetRaisesInterrupt(dev, irqs);
}
