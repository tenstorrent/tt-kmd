// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests for TENSTORRENT_IOCTL_DMA_TRANSFER, host-to-device DMA on Blackhole.
//
// Verify that one descriptor delivers its data, for several sizes and alignments.
// Verify that many requests of one descriptor each work back to back.
// Verify that a request with the most descriptors allowed delivers all of them.
// Verify that a request may touch more regions than the driver has windows.
// Verify that the same address on two endpoints is two different places.
// Verify that a descriptor may cross a 2M boundary, also where the driver runs
// out of windows.
// Verify that the source can be pinned memory as well as a DMA buffer.
// Verify that an invalid descriptor is rejected with its index, and that the
// valid ones next to it are not transferred.
// Verify that invalid requests are rejected, with no descriptor named.
// Verify that device-to-host is rejected with EOPNOTSUPP.
// Verify that a transfer without DMA_ENABLE is rejected with EPERM.
// Verify that threads can transfer at the same time, sharing an fd or not.
// Verify that UNPIN_PAGES fails with EBUSY during a transfer and works after it.
// Verify that closing the fd during a transfer lets the transfer finish.
//
// Where DMA_ENABLE fails with EOPNOTSUPP, these tests are skipped.

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "test_failure.h"
#include "tlbs.h"
#include "util.h"

namespace
{


// DRAM that the tests may overwrite.
constexpr uint64_t DRAM_ADDR = 0x40000000;

struct NocEndpoint
{
    uint16_t x;
    uint16_t y;
};

NocEndpoint dram(const EnumeratedDevice &dev)
{
    return is_blackhole_noc_translation_enabled(dev) ? NocEndpoint{17, 12} : NocEndpoint{0, 0};
}

// A different DRAM bank than dram().
NocEndpoint other_dram(const EnumeratedDevice &dev)
{
    return is_blackhole_noc_translation_enabled(dev) ? NocEndpoint{17, 15} : NocEndpoint{0, 2};
}

int dma_enable(int fd)
{
    tenstorrent_dma_enable enable{};
    enable.argsz = sizeof(enable);

    return ioctl(fd, TENSTORRENT_IOCTL_DMA_ENABLE, &enable) == 0 ? 0 : errno;
}

// An fd with DMA enabled.
DevFd open_for_dma(const EnumeratedDevice &dev)
{
    DevFd dev_fd(dev.path);

    if (dma_enable(dev_fd.get()) != 0)
        THROW_TEST_FAILURE("DMA_ENABLE failed");

    return dev_fd;
}

// Host memory that the device can read, filled with a byte pattern that starts
// at first and never contains 0.
class DmaBuffer
{
public:
    DmaBuffer(int fd, size_t size, uint8_t first = 1)
        : size(size)
    {
        tenstorrent_allocate_dma_buf alloc{};
        alloc.in.requested_size = size;

        if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &alloc) != 0)
            throw_system_error("ALLOCATE_DMA_BUF failed");
        address = alloc.out.physical_address;

        void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc.out.mapping_offset);
        if (p == MAP_FAILED)
            throw_system_error("Mapping a DMA buffer failed");

        bytes.resize(size);
        for (size_t i = 0; i < size; i++)
            bytes[i] = 1 + (first - 1 + i) % 251;
        std::memcpy(p, bytes.data(), size);

        // The mapping would keep the file open after close().
        munmap(p, size);
    }

    std::vector<uint8_t> slice(size_t offset, size_t length) const
    {
        return {bytes.begin() + offset, bytes.begin() + offset + length};
    }

    uint64_t address;
    size_t size;

private:
    std::vector<uint8_t> bytes;
};

tenstorrent_dma_desc make_desc(uint64_t host_addr, NocEndpoint to, uint64_t noc_addr, uint32_t size)
{
    tenstorrent_dma_desc desc{};
    desc.host_addr = host_addr;
    desc.noc_addr = noc_addr;
    desc.size = size;
    desc.x = to.x;
    desc.y = to.y;
    return desc;
}

tenstorrent_dma_transfer make_request(const std::vector<tenstorrent_dma_desc> &descs)
{
    tenstorrent_dma_transfer request{};
    request.argsz = sizeof(request);
    request.direction = TENSTORRENT_DMA_HOST_TO_DEVICE;
    request.descs = reinterpret_cast<uintptr_t>(descs.data());
    request.count = descs.size();
    return request;
}

// Returns 0 or the errno, and leaves error_index in the request.
int run(int fd, tenstorrent_dma_transfer &request)
{
    return ioctl(fd, TENSTORRENT_IOCTL_DMA_TRANSFER, &request) == 0 ? 0 : errno;
}

int transfer(int fd, const std::vector<tenstorrent_dma_desc> &descs)
{
    auto request = make_request(descs);
    return run(fd, request);
}

// Call f for each 32-bit word that [addr, addr + size) touches.
void for_each_word(int fd, NocEndpoint at, uint64_t addr, size_t size,
                   const std::function<void(TlbWindow2M &, uint64_t word, uint64_t offset)> &f)
{
    uint64_t end = addr + size;

    for (uint64_t base = addr & ~(TWO_MEG - 1); base < end; base += TWO_MEG) {
        TlbWindow2M window(fd, at.x, at.y, base);

        for (uint64_t word = std::max<uint64_t>(base, addr & ~3ULL); word < std::min<uint64_t>(base + TWO_MEG, end); word += 4)
            f(window, word, word - base);
    }
}

std::vector<uint8_t> read_device(int fd, NocEndpoint at, uint64_t addr, size_t size)
{
    std::vector<uint8_t> data(size);

    for_each_word(fd, at, addr, size, [&](TlbWindow2M &window, uint64_t word, uint64_t offset) {
        uint32_t value = window.read32(offset);

        for (uint64_t byte = 0; byte < 4; byte++) {
            if (word + byte >= addr && word + byte < addr + size)
                data[word + byte - addr] = value >> (8 * byte);
        }
    });

    return data;
}

// A transfer returns once its writes are issued, so give them time to land.
void expect_on_device(int fd, NocEndpoint at, uint64_t addr, const std::vector<uint8_t> &expected,
                      const std::string &what)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);

    while (read_device(fd, at, addr, expected.size()) != expected) {
        if (std::chrono::steady_clock::now() > deadline)
            THROW_TEST_FAILURE("Wrong data on the device: " + what);
    }
}

// Waits for the zeros to land: DMA uses other windows, so nothing else keeps
// them from overwriting its data.
void clear_device(int fd, NocEndpoint at, uint64_t addr, size_t size)
{
    for_each_word(fd, at, addr, size, [](TlbWindow2M &window, uint64_t, uint64_t offset) {
        window.write32(offset, 0);
    });
    expect_on_device(fd, at, addr, std::vector<uint8_t>(size, 0), "cleared memory");
}

void VerifySingleDescriptor(const EnumeratedDevice &dev)
{
    struct
    {
        uint32_t size;
        uint32_t host_offset;
        uint32_t noc_offset;
    } cases[] = {
        {4, 0, 0},
        {64, 0, 0},
        {4096, 0, 0},
        {65536, 0, 0},
        {1, 0, 0},
        {3, 1, 5},
        {4097, 7, 66},
    };

    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);

    for (const auto &c : cases) {
        uint64_t noc_addr = DRAM_ADDR + c.noc_offset;
        clear_device(fd, to, DRAM_ADDR, 65536 + 128);

        if (transfer(fd, {make_desc(source.address + c.host_offset, to, noc_addr, c.size)}) != 0)
            THROW_TEST_FAILURE("Transfer of " + std::to_string(c.size) + " bytes failed");

        // The bytes before the first one and after the last one must stay 0.
        auto data = source.slice(c.host_offset, c.size);
        std::vector<uint8_t> expected(c.noc_offset, 0);
        expected.insert(expected.end(), data.begin(), data.end());
        expected.push_back(0);
        expect_on_device(fd, to, DRAM_ADDR, expected, std::to_string(c.size) + " bytes");
    }
}

void VerifyBackToBackSingleDescriptors(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);
    clear_device(fd, to, DRAM_ADDR, 64000);

    for (uint32_t i = 0; i < 1000; i++) {
        if (transfer(fd, {make_desc(source.address + i * 64, to, DRAM_ADDR + i * 64, 64)}) != 0)
            THROW_TEST_FAILURE("Transfer " + std::to_string(i) + " of 1000 failed");
    }

    expect_on_device(fd, to, DRAM_ADDR, source.slice(0, 64000), "1000 requests of 64 bytes");
}

void VerifyMostDescriptors(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);
    clear_device(fd, to, DRAM_ADDR, 65536);

    std::vector<tenstorrent_dma_desc> descs;
    for (uint32_t i = 0; i < 1024; i++)
        descs.push_back(make_desc(source.address + i * 64, to, DRAM_ADDR + i * 64, 64));

    if (transfer(fd, descs) != 0)
        THROW_TEST_FAILURE("Transfer with 1024 descriptors failed");

    expect_on_device(fd, to, DRAM_ADDR, source.slice(0, 65536), "1024 descriptors");
}

// The driver has 8 data windows of 2M.
void VerifyManyRegions(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);

    for (uint32_t regions : {8, 9, 16, 20}) {
        std::vector<tenstorrent_dma_desc> descs;

        for (uint32_t i = 0; i < regions; i++) {
            clear_device(fd, to, DRAM_ADDR + i * TWO_MEG, 1024);
            descs.push_back(make_desc(source.address + i * 1024, to, DRAM_ADDR + i * TWO_MEG, 1024));
        }

        if (transfer(fd, descs) != 0)
            THROW_TEST_FAILURE("Transfer to " + std::to_string(regions) + " regions failed");

        for (uint32_t i = 0; i < regions; i++)
            expect_on_device(fd, to, DRAM_ADDR + i * TWO_MEG, source.slice(i * 1024, 1024),
                             "region " + std::to_string(i) + " of " + std::to_string(regions));
    }
}

void VerifyTwoEndpoints(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);
    NocEndpoint other = other_dram(dev);
    clear_device(fd, to, DRAM_ADDR, 1024);
    clear_device(fd, other, DRAM_ADDR, 1024);

    if (transfer(fd, {make_desc(source.address, to, DRAM_ADDR, 1024),
                      make_desc(source.address + 1024, other, DRAM_ADDR, 1024)}) != 0)
        THROW_TEST_FAILURE("Transfer to two endpoints failed");

    expect_on_device(fd, to, DRAM_ADDR, source.slice(0, 1024), "first of two endpoints");
    expect_on_device(fd, other, DRAM_ADDR, source.slice(1024, 1024), "second of two endpoints");
}

void VerifyDescriptorAcrossRegions(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);
    uint64_t noc_addr = DRAM_ADDR + TWO_MEG - 4096;
    clear_device(fd, to, noc_addr, 8192);

    if (transfer(fd, {make_desc(source.address, to, noc_addr, 8192)}) != 0)
        THROW_TEST_FAILURE("Transfer across a 2M boundary failed");

    expect_on_device(fd, to, noc_addr, source.slice(0, 8192), "across a 2M boundary");
}

// The first descriptor takes one of the driver's 8 windows and the next three take
// two each, so the last one gets a window for its first half only.
void VerifySplitDescriptor(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);
    std::vector<tenstorrent_dma_desc> descs = {make_desc(source.address, to, DRAM_ADDR, 8192)};

    for (uint32_t i = 1; i < 5; i++)
        descs.push_back(make_desc(source.address + i * 8192, to, DRAM_ADDR + 2 * i * TWO_MEG - 4096, 8192));

    for (const auto &desc : descs)
        clear_device(fd, to, desc.noc_addr, desc.size);

    if (transfer(fd, descs) != 0)
        THROW_TEST_FAILURE("Transfer with a descriptor split by the windows failed");

    for (uint32_t i = 0; i < 5; i++)
        expect_on_device(fd, to, descs[i].noc_addr, source.slice(i * 8192, 8192),
                         "descriptor " + std::to_string(i) + " of 5 in 9 regions");
}

// One page of ordinary memory, pinned for the device.
class PinnedPage
{
public:
    explicit PinnedPage(int fd)
        : fd(fd), memory(std::aligned_alloc(page_size(), page_size()))
    {
        std::memset(memory.get(), 0x5a, page_size());
        pin();
    }

    void pin()
    {
        tenstorrent_pin_pages request{};
        request.in.output_size_bytes = sizeof(request.out);
        request.in.virtual_address = reinterpret_cast<uintptr_t>(memory.get());
        request.in.size = page_size();
        if (ioctl(fd, TENSTORRENT_IOCTL_PIN_PAGES, &request) != 0)
            throw_system_error("PIN_PAGES failed");
        address = request.out.physical_address;
    }

    int unpin()
    {
        tenstorrent_unpin_pages unpin{};
        unpin.in.virtual_address = reinterpret_cast<uintptr_t>(memory.get());
        unpin.in.size = page_size();
        return ioctl(fd, TENSTORRENT_IOCTL_UNPIN_PAGES, &unpin) == 0 ? 0 : errno;
    }

    uint64_t address;

private:
    int fd;
    std::unique_ptr<void, Freer> memory;
};

void VerifyPinnedSource(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    PinnedPage source(fd);
    NocEndpoint to = dram(dev);
    clear_device(fd, to, DRAM_ADDR, 4096);

    if (transfer(fd, {make_desc(source.address, to, DRAM_ADDR, 4096)}) != 0)
        THROW_TEST_FAILURE("Transfer from pinned memory failed");

    expect_on_device(fd, to, DRAM_ADDR, std::vector<uint8_t>(4096, 0x5a), "pinned memory");
}

void VerifyInvalidDescriptors(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    NocEndpoint to = dram(dev);

    DevFd other_fd(dev.path);
    DmaBuffer other_source(other_fd.get(), 65536);

    struct
    {
        const char *what;
        std::function<void(tenstorrent_dma_desc &)> spoil;
    } cases[] = {
        {"size 0", [](auto &d) { d.size = 0; }},
        {"x of 64", [](auto &d) { d.x = 64; }},
        {"y of 64", [](auto &d) { d.y = 64; }},
        {"noc of 2", [](auto &d) { d.noc = 2; }},
        {"non-zero reserved byte", [](auto &d) { d.reserved[6] = 1; }},
        {"NOC address range that wraps", [](auto &d) { d.noc_addr = 0xffffffffffffffc0; d.size = 128; }},
        {"host address range that wraps", [](auto &d) { d.host_addr = 0xffffffffffffffc0; d.size = 128; }},
        {"host range that ends past the buffer", [&](auto &d) { d.host_addr = source.address + 65536 - 32; }},
        {"host range that starts before the buffer", [&](auto &d) { d.host_addr = source.address - 32; }},
        {"another fd's buffer", [&](auto &d) { d.host_addr = other_source.address; }},
    };

    for (const auto &c : cases) {
        std::vector<tenstorrent_dma_desc> descs(4, make_desc(source.address, to, DRAM_ADDR, 64));
        c.spoil(descs[2]);
        clear_device(fd, to, DRAM_ADDR, 64);

        auto request = make_request(descs);
        if (run(fd, request) != EINVAL)
            THROW_TEST_FAILURE(std::string("Should fail with EINVAL: ") + c.what);
        if (request.error_index != 2)
            THROW_TEST_FAILURE(std::string("error_index should be 2: ") + c.what);
        if (read_device(fd, to, DRAM_ADDR, 64) != std::vector<uint8_t>(64, 0))
            THROW_TEST_FAILURE(std::string("Data transferred despite ") + c.what);
    }
}

void VerifyInvalidRequests(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    std::vector<tenstorrent_dma_desc> descs(1025, make_desc(source.address, dram(dev), DRAM_ADDR, 64));

    struct
    {
        const char *what;
        int error;
        uint32_t error_index;	// 0 is what the request starts with
        std::function<void(tenstorrent_dma_transfer &)> spoil;
    } cases[] = {
        {"short argsz", EINVAL, 0, [](auto &r) { r.argsz = sizeof(r) - 1; }},
        {"unknown flag", EINVAL, TENSTORRENT_DMA_NO_DESC, [](auto &r) { r.flags = 1; }},
        {"non-zero reserved field", EINVAL, TENSTORRENT_DMA_NO_DESC, [](auto &r) { r.reserved = 1; }},
        {"direction 0", EINVAL, TENSTORRENT_DMA_NO_DESC, [](auto &r) { r.direction = 0; }},
        {"direction 3", EINVAL, TENSTORRENT_DMA_NO_DESC, [](auto &r) { r.direction = 3; }},
        {"no descriptors", EINVAL, TENSTORRENT_DMA_NO_DESC, [](auto &r) { r.count = 0; }},
        {"1025 descriptors", EINVAL, TENSTORRENT_DMA_NO_DESC, [](auto &r) { r.count = 1025; }},
        {"unreadable descriptors", EFAULT, 0, [](auto &r) { r.descs = 0; }},
    };

    for (const auto &c : cases) {
        auto request = make_request(descs);
        request.count = 1;
        c.spoil(request);

        if (run(fd, request) != c.error)
            THROW_TEST_FAILURE(std::string("Wrong error for ") + c.what);
        if (request.error_index != c.error_index)
            THROW_TEST_FAILURE(std::string("Wrong error_index for ") + c.what);
    }
}

// As from a program built against a newer header with a longer struct.
void VerifyLongerRequest(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    std::vector<tenstorrent_dma_desc> descs = {make_desc(source.address, dram(dev), DRAM_ADDR, 64)};

    struct
    {
        tenstorrent_dma_transfer request;
        uint64_t unknown_field;
    } longer{make_request(descs), 0};
    longer.request.argsz = sizeof(longer);

    if (run(fd, longer.request) != 0)
        THROW_TEST_FAILURE("A longer struct should work if the unknown field is 0");

    longer.unknown_field = 1;
    if (run(fd, longer.request) != E2BIG)
        THROW_TEST_FAILURE("A longer struct should fail with E2BIG if the unknown field is not 0");
}

void VerifyRequestSizeLimit(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    std::unique_ptr<DmaBuffer> source;

    // Without an IOMMU, the host may have no contiguous 8 MiB.
    try {
        source = std::make_unique<DmaBuffer>(fd, 8 << 20);
    } catch (const std::system_error &e) {
        std::cout << "No 8 MiB DMA buffer, skipping the DMA_TRANSFER size limit test.\n";
        return;
    }

    // 1024 times 4 MiB is the limit of 4 GiB, so this is 1 KiB over.
    std::vector<tenstorrent_dma_desc> descs(1024, make_desc(source->address, dram(dev), DRAM_ADDR, (4 << 20) + 1));

    auto request = make_request(descs);
    if (run(fd, request) != E2BIG)
        THROW_TEST_FAILURE("More than 4 GiB should fail with E2BIG");
    if (request.error_index != 0)
        THROW_TEST_FAILURE("error_index should not be set for a request that is too large");
}

void VerifyDeviceToHostUnsupported(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);
    std::vector<tenstorrent_dma_desc> descs = {make_desc(source.address, dram(dev), DRAM_ADDR, 64)};

    auto request = make_request(descs);
    request.direction = TENSTORRENT_DMA_DEVICE_TO_HOST;
    if (run(fd, request) != EOPNOTSUPP)
        THROW_TEST_FAILURE("Device-to-host should fail with EOPNOTSUPP");
}

void VerifyTransferNeedsEnable(const EnumeratedDevice &dev)
{
    DevFd enabled_fd = open_for_dma(dev);
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);

    if (transfer(fd, {make_desc(source.address, dram(dev), DRAM_ADDR, 64)}) != EPERM)
        THROW_TEST_FAILURE("DMA_TRANSFER without DMA_ENABLE should fail with EPERM");
}

// 8 threads, each with its own 2M region and source.
void VerifyThreads(const EnumeratedDevice &dev, bool share_fd)
{
    DevFd shared_fd = open_for_dma(dev);
    DmaBuffer source(shared_fd.get(), 65536);
    NocEndpoint to = dram(dev);
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};

    for (uint32_t t = 0; t < 8; t++)
        clear_device(shared_fd.get(), to, DRAM_ADDR + t * TWO_MEG, 6400);

    for (uint32_t t = 0; t < 8; t++) {
        threads.emplace_back([&, t] {
            try {
                std::unique_ptr<DevFd> own_fd;
                std::unique_ptr<DmaBuffer> own_source;
                int fd = shared_fd.get();
                uint64_t host_addr = source.address;

                if (!share_fd) {
                    own_fd = std::make_unique<DevFd>(open_for_dma(dev));
                    fd = own_fd->get();
                    own_source = std::make_unique<DmaBuffer>(fd, 65536);
                    host_addr = own_source->address;
                }

                for (uint32_t i = 0; i < 100; i++) {
                    if (transfer(fd, {make_desc(host_addr + t * 6400 + i * 64, to,
                                                DRAM_ADDR + t * TWO_MEG + i * 64, 64)}) != 0)
                        failures++;
                }
            } catch (const std::exception &e) {
                std::cerr << e.what() << '\n';
                failures++;
            }
        });
    }

    for (auto &thread : threads)
        thread.join();

    if (failures != 0)
        THROW_TEST_FAILURE("Transfers failed with 8 threads");

    for (uint32_t t = 0; t < 8; t++)
        expect_on_device(shared_fd.get(), to, DRAM_ADDR + t * TWO_MEG, source.slice(t * 6400, 6400),
                         "thread " + std::to_string(t));
}

// A transfer in another thread that lasts long enough to act on it meanwhile:
// 1 GiB, as 1024 copies of 1 MiB. They go to 16 regions, 64 to each in turn, so
// the driver has to go on with the second half when the first is done.
class LongTransfer
{
public:
    static constexpr uint64_t LAST_REGION = DRAM_ADDR + 15 * TWO_MEG;

    LongTransfer(int fd, const DmaBuffer &source, NocEndpoint to)
        : thread([=, address = source.address] {
              std::vector<tenstorrent_dma_desc> descs;
              for (uint32_t i = 0; i < 1024; i++)
                  descs.push_back(make_desc(address, to, DRAM_ADDR + i / 64 * TWO_MEG, 1 << 20));
              result = transfer(fd, descs);
              done = true;
          })
    {
    }

    ~LongTransfer()
    {
        if (thread.joinable())
            thread.join();
    }

    // Wait until the driver has the transfer: from then on, the fd's memory
    // can't be unpinned.
    void wait_until_busy(PinnedPage &page)
    {
        while (!done) {
            if (page.unpin() == EBUSY)
                return;
            page.pin();
        }

        THROW_TEST_FAILURE("The transfer ended before UNPIN_PAGES failed with EBUSY");
    }

    int join()
    {
        thread.join();
        return result;
    }

private:
    std::atomic<bool> done{false};
    int result = -1;
    std::thread thread;
};

void VerifyUnpinDuringTransfer(const EnumeratedDevice &dev)
{
    DevFd dev_fd = open_for_dma(dev);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 1 << 20);
    PinnedPage page(fd);

    LongTransfer long_transfer(fd, source, dram(dev));
    long_transfer.wait_until_busy(page);

    if (long_transfer.join() != 0)
        THROW_TEST_FAILURE("Transfer of 1 GiB failed");
    if (page.unpin() != 0)
        THROW_TEST_FAILURE("UNPIN_PAGES after the transfer failed");
}

void VerifyCloseDuringTransfer(const EnumeratedDevice &dev)
{
    auto dev_fd = std::make_unique<DevFd>(open_for_dma(dev));
    DmaBuffer source(dev_fd->get(), 1 << 20);
    PinnedPage page(dev_fd->get());
    NocEndpoint to = dram(dev);
    uint64_t tail = LongTransfer::LAST_REGION + (1 << 20) - 4096;
    clear_device(dev_fd->get(), to, tail, 4096);

    LongTransfer long_transfer(dev_fd->get(), source, to);
    long_transfer.wait_until_busy(page);
    dev_fd.reset();

    if (long_transfer.join() != 0)
        THROW_TEST_FAILURE("Closing the fd made its transfer fail");

    // DMA still works for the next user.
    DevFd next_fd = open_for_dma(dev);
    int fd = next_fd.get();
    expect_on_device(fd, to, tail, source.slice((1 << 20) - 4096, 4096),
                     "transfer whose fd was closed");

    DmaBuffer next_source(fd, 65536, 100);
    if (transfer(fd, {make_desc(next_source.address, to, DRAM_ADDR, 4096)}) != 0)
        THROW_TEST_FAILURE("Transfer after closing another fd failed");
    expect_on_device(fd, to, DRAM_ADDR, next_source.slice(0, 4096), "transfer after closing another fd");
}

void VerifyUnsupportedWormhole(const EnumeratedDevice &dev)
{
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    DmaBuffer source(fd, 65536);

    if (transfer(fd, {make_desc(source.address, {0, 0}, DRAM_ADDR, 64)}) != EOPNOTSUPP)
        THROW_TEST_FAILURE("DMA_TRANSFER should be unsupported on Wormhole");
}

bool dma_supported(const EnumeratedDevice &dev)
{
    DevFd dev_fd(dev.path);
    return dma_enable(dev_fd.get()) != EOPNOTSUPP;
}

} // namespace

void TestDmaTransfer(const EnumeratedDevice &dev)
{
    if (dev.type == Wormhole) {
        VerifyUnsupportedWormhole(dev);
        return;
    }

    if (!dma_supported(dev)) {
        std::cout << "DMA_ENABLE is not supported here, skipping the DMA_TRANSFER tests.\n";
        return;
    }

    VerifySingleDescriptor(dev);
    VerifyBackToBackSingleDescriptors(dev);
    VerifyMostDescriptors(dev);
    VerifyManyRegions(dev);
    VerifyTwoEndpoints(dev);
    VerifyDescriptorAcrossRegions(dev);
    VerifySplitDescriptor(dev);
    VerifyPinnedSource(dev);
    VerifyInvalidDescriptors(dev);
    VerifyInvalidRequests(dev);
    VerifyLongerRequest(dev);
    VerifyRequestSizeLimit(dev);
    VerifyDeviceToHostUnsupported(dev);
    VerifyTransferNeedsEnable(dev);
    VerifyThreads(dev, false);
    VerifyThreads(dev, true);
    VerifyUnpinDuringTransfer(dev);
    VerifyCloseDuringTransfer(dev);
}
