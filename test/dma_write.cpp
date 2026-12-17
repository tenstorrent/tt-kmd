// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests for TENSTORRENT_IOCTL_DMA_WRITE, host-to-device DMA on Blackhole.
// They need an IOMMU and are skipped without one, or when GET_DEVICE_INFO says
// the device can't do DMA (old firmware).
//
// Verify that data written by DMA reads back through a TLB window, for many
// descriptors spread over many windows, including one that ends exactly at the
// end of its window, and from an ALLOCATE_DMA_BUF buffer.
// Verify that a request fails with EINVAL for a wrong argsz, non-zero flags or
// reserved, a count of 0 or over the limit, a bad work_tlb, and a descriptor
// of size 0, naming a window that isn't the fd's or is work_tlb, or running
// past the end of its window; and that error_index names the descriptor.
// Verify that a request fails with EFAULT for unreadable descriptors and for a
// source that is unpinned, runs past the end of a pinning or a DMA buffer, was
// pinned by another fd, or wraps around the address space.
// Verify that UNPIN_PAGES, FREE_TLB and CONFIGURE_TLB fail with EBUSY while
// the fd has DMA in flight and succeed afterwards.
// Verify that DMA works again after a PCIe link reset.

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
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

constexpr uint64_t WINDOW_SIZE = TWO_MEG;
constexpr uint32_t NO_INDEX = 0xdeadbeef;

std::mt19937_64 RNG{std::random_device{}()};

int pin_pages(int fd, void *p, size_t size, uint64_t *iova)
{
    tenstorrent_pin_pages pin{};
    pin.in.output_size_bytes = sizeof(pin.out);
    pin.in.virtual_address = reinterpret_cast<uintptr_t>(p);
    pin.in.size = size;

    if (ioctl(fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin) != 0)
        return -1;

    *iova = pin.out.physical_address;
    return 0;
}

int unpin_pages(int fd, void *p, size_t size)
{
    tenstorrent_unpin_pages unpin{};
    unpin.in.virtual_address = reinterpret_cast<uintptr_t>(p);
    unpin.in.size = size;

    return ioctl(fd, TENSTORRENT_IOCTL_UNPIN_PAGES, &unpin);
}

// Page-aligned host memory full of random bytes, pinned by one fd.
class PinnedBuffer
{
public:
    PinnedBuffer(int fd, size_t size)
        : fd(fd), size(size), mem(std::aligned_alloc(page_size(), size))
    {
        if (!mem)
            THROW_TEST_FAILURE("aligned_alloc failed");

        for (size_t i = 0; i < size; i++)
            bytes()[i] = static_cast<uint8_t>(RNG());

        if (pin_pages(fd, mem.get(), size, &iova_) != 0)
            throw_system_error("PIN_PAGES failed");
        pinned = true;
    }

    ~PinnedBuffer()
    {
        if (pinned)
            unpin_pages(fd, mem.get(), size);
    }

    int unpin()
    {
        int r = unpin_pages(fd, mem.get(), size);
        if (r == 0)
            pinned = false;
        return r;
    }

    uint64_t iova() const { return iova_; }
    uint8_t *bytes() { return static_cast<uint8_t *>(mem.get()); }

private:
    int fd;
    size_t size;
    std::unique_ptr<void, Freer> mem;
    uint64_t iova_ = 0;
    bool pinned = false;
};

// DRAM the tests may scribble on, in 2M regions from base.
struct Target
{
    uint16_t x;
    uint16_t y;
    uint64_t base;

    uint64_t region(unsigned int i) const { return base + i * WINDOW_SIZE; }
};

Target pick_target(const EnumeratedDevice &dev)
{
    bool translated = is_blackhole_noc_translation_enabled(dev);
    Target t;

    // The DRAM core the TLB tests use. The regions start in its first 512M.
    t.x = translated ? 17 : 0;
    t.y = translated ? 12 : 0;
    t.base = (RNG() % 256) * WINDOW_SIZE;
    return t;
}

// A 2M window of one fd, not mapped, optionally pointed at a region.
class Window
{
public:
    explicit Window(int fd, size_t size = WINDOW_SIZE) : fd(fd)
    {
        tenstorrent_allocate_tlb a{};
        a.in.size = size;
        if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &a) != 0)
            throw_system_error("ALLOCATE_TLB failed");
        id_ = a.out.id;
    }

    Window(int fd, const Target &t, uint64_t addr) : Window(fd)
    {
        if (configure(t, addr) != 0)
            throw_system_error("CONFIGURE_TLB failed");
    }

    ~Window() { release(); }

    Window(const Window &) = delete;
    Window &operator=(const Window &) = delete;

    int configure(const Target &t, uint64_t addr)
    {
        tenstorrent_configure_tlb c{};
        c.in.id = id_;
        c.in.config.addr = addr & ~(WINDOW_SIZE - 1);
        c.in.config.x_end = t.x;
        c.in.config.y_end = t.y;
        return ioctl(fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &c);
    }

    int release()
    {
        if (freed)
            return 0;
        tenstorrent_free_tlb f{};
        f.in.id = id_;
        int r = ioctl(fd, TENSTORRENT_IOCTL_FREE_TLB, &f);
        if (r == 0)
            freed = true;
        return r;
    }

    uint32_t id() const { return id_; }

private:
    int fd;
    uint32_t id_ = 0;
    bool freed = false;
};

tenstorrent_dma_desc make_desc(uint64_t src, const Window &w, uint64_t offset, uint32_t size)
{
    tenstorrent_dma_desc d{};
    d.host_addr = src;
    d.offset = offset;
    d.size = size;
    d.tlb_id = w.id();
    return d;
}

// Returns 0 or -errno; *error_index is what the driver left there.
int dma_write(int fd, const tenstorrent_dma_desc *descs, uint32_t count, uint32_t work_tlb,
              uint32_t *error_index = nullptr, uint32_t flags = 0, uint32_t reserved = 0,
              uint32_t argsz = sizeof(tenstorrent_dma_write))
{
    tenstorrent_dma_write args{};
    args.argsz = argsz;
    args.flags = flags;
    args.descs = reinterpret_cast<uintptr_t>(descs);
    args.count = count;
    args.work_tlb = work_tlb;
    args.error_index = NO_INDEX;
    args.reserved = reserved;

    int r = ioctl(fd, TENSTORRENT_IOCTL_DMA_WRITE, &args) == 0 ? 0 : -errno;
    if (error_index)
        *error_index = args.error_index;
    return r;
}

void verify_device_data(int fd, const Target &t, uint64_t addr, const uint8_t *expected, size_t size)
{
    TlbWindow2M window(fd, t.x, t.y, addr);

    for (size_t i = 0; i < size; i += 4) {
        uint32_t want;
        std::memcpy(&want, expected + i, sizeof(want));
        if (window.read32(i) != want)
            THROW_TEST_FAILURE("DMA_WRITE data mismatch");
    }
}

void expect_result(int got, int want, const char *what)
{
    if (got != want)
        THROW_TEST_FAILURE(std::string("DMA_WRITE ") + what + ": got " + std::to_string(got) +
                           ", expected " + std::to_string(want));
}

void expect_rejected(int fd, const tenstorrent_dma_desc *descs, uint32_t count, uint32_t work_tlb, int want,
                     uint32_t want_index, const char *what)
{
    uint32_t index;

    expect_result(dma_write(fd, descs, count, work_tlb, &index), want, what);
    if (index != want_index)
        THROW_TEST_FAILURE(std::string("DMA_WRITE ") + what + ": error_index " + std::to_string(index) +
                           ", expected " + std::to_string(want_index));
}

// Two descriptors in each of many windows, from different parts of the
// source, the second of each ending exactly at the end of its window.
void VerifyDmaWriteManyWindows(const EnumeratedDevice &dev, const Target &t)
{
    constexpr uint32_t SIZE = 4096;
    constexpr unsigned int WINDOWS = 24;
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    PinnedBuffer src(fd, 2 * WINDOWS * SIZE);
    Window work(fd);
    std::vector<std::unique_ptr<Window>> windows;
    std::vector<tenstorrent_dma_desc> descs;

    for (unsigned int w = 0; w < WINDOWS; w++) {
        windows.push_back(std::make_unique<Window>(fd, t, t.region(w)));
        descs.push_back(make_desc(src.iova() + (2 * w) * SIZE, *windows[w], 0x2000, SIZE));
        descs.push_back(make_desc(src.iova() + (2 * w + 1) * SIZE, *windows[w], WINDOW_SIZE - SIZE, SIZE));
    }

    expect_result(dma_write(fd, descs.data(), descs.size(), work.id()), 0, "over many windows");

    for (unsigned int w = 0; w < WINDOWS; w++) {
        verify_device_data(fd, t, t.region(w) + 0x2000, src.bytes() + (2 * w) * SIZE, SIZE);
        verify_device_data(fd, t, t.region(w) + WINDOW_SIZE - SIZE, src.bytes() + (2 * w + 1) * SIZE, SIZE);
    }

    // Retargeting a window between calls moves where its descriptors land.
    if (windows[0]->configure(t, t.region(WINDOWS)) != 0)
        throw_system_error("CONFIGURE_TLB failed");
    expect_result(dma_write(fd, descs.data(), 1, work.id()), 0, "after retargeting a window");
    verify_device_data(fd, t, t.region(WINDOWS) + 0x2000, src.bytes(), SIZE);
}

void VerifyDmaWriteRejected(const EnumeratedDevice &dev, const Target &t)
{
    constexpr uint32_t SIZE = 64 * 1024;
    DevFd dev_fd(dev.path);
    DevFd other_fd(dev.path);
    int fd = dev_fd.get();
    PinnedBuffer src(fd, SIZE);
    PinnedBuffer other(other_fd.get(), SIZE);
    Window work(fd);
    Window data(fd, t, t.region(0));
    Window others(other_fd.get(), t, t.region(0));
    Window big(fd, FOUR_GIG);
    uint32_t index;

    tenstorrent_dma_desc good = make_desc(src.iova(), data, 0, 256);
    tenstorrent_dma_desc d[3] = {good, good, good};

    expect_result(dma_write(fd, &good, 1, work.id(), nullptr, 1), -EINVAL, "with non-zero flags");
    expect_result(dma_write(fd, &good, 1, work.id(), nullptr, 0, 1), -EINVAL, "with non-zero reserved");
    expect_result(dma_write(fd, &good, 1, work.id(), nullptr, 0, 0, sizeof(tenstorrent_dma_write) - 4), -EINVAL,
                  "with a short argsz");
    expect_rejected(fd, &good, 0, work.id(), -EINVAL, NO_INDEX, "with no descriptors");

    std::vector<tenstorrent_dma_desc> too_many(TENSTORRENT_DMA_MAX_DESCS + 1, good);
    expect_rejected(fd, too_many.data(), too_many.size(), work.id(), -EINVAL, NO_INDEX, "with too many descriptors");

    expect_rejected(fd, &good, 1, 100000, -EINVAL, NO_INDEX, "with a work_tlb out of range");
    expect_rejected(fd, &good, 1, others.id(), -EINVAL, NO_INDEX, "with another fd's work_tlb");
    expect_rejected(fd, &good, 1, big.id(), -EINVAL, NO_INDEX, "with a 4G work_tlb");

    d[1] = make_desc(src.iova(), data, 0, 0);
    expect_rejected(fd, d, 3, work.id(), -EINVAL, 1, "with a size of 0");

    d[1] = make_desc(src.iova(), data, WINDOW_SIZE - 4, 8);
    expect_rejected(fd, d, 3, work.id(), -EINVAL, 1, "running past the end of its window");

    d[1] = make_desc(src.iova(), data, ~0ULL - 4, 8);
    expect_rejected(fd, d, 3, work.id(), -EINVAL, 1, "with an offset that wraps around");

    d[1] = good;
    d[2] = make_desc(src.iova(), work, 0, 256);
    expect_rejected(fd, d, 3, work.id(), -EINVAL, 2, "through its own work_tlb");

    d[2] = make_desc(src.iova(), others, 0, 256);
    expect_rejected(fd, d, 3, work.id(), -EINVAL, 2, "through another fd's window");

    d[2] = good;
    d[2].tlb_id = 100000;
    expect_rejected(fd, d, 3, work.id(), -EINVAL, 2, "through a window out of range");

    d[2] = good;
    d[0] = make_desc(src.iova() + SIZE, data, 0, 256);
    expect_rejected(fd, d, 3, work.id(), -EFAULT, 0, "from past the end of a pinning");

    d[0] = make_desc(src.iova() + SIZE - 4, data, 0, 8);
    expect_rejected(fd, d, 3, work.id(), -EFAULT, 0, "running off the end of a pinning");

    d[0] = make_desc(other.iova(), data, 0, 256);
    expect_rejected(fd, d, 3, work.id(), -EFAULT, 0, "from another fd's pinning");

    d[0] = make_desc(~0ULL - 4, data, 0, 8);
    expect_rejected(fd, d, 3, work.id(), -EFAULT, 0, "from a source that wraps around");

    expect_rejected(fd, nullptr, 1, work.id(), -EFAULT, NO_INDEX, "with unreadable descriptors");

    // And the request that was right all along still runs.
    expect_result(dma_write(fd, &good, 1, work.id(), &index), 0, "after rejections");
    if (index != NO_INDEX)
        THROW_TEST_FAILURE("DMA_WRITE wrote error_index on success");
}

// A source in an ALLOCATE_DMA_BUF buffer, up to the buffer's end; and sources
// past or across that end.
void VerifyDmaWriteFromDmaBuf(const EnumeratedDevice &dev, const Target &t)
{
    constexpr uint32_t SIZE = 64 * 1024;
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    Window work(fd);
    Window data(fd, t, t.region(0));

    tenstorrent_allocate_dma_buf alloc{};
    alloc.in.requested_size = SIZE;
    alloc.in.buf_index = 0;
    if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &alloc) != 0)
        throw_system_error("ALLOCATE_DMA_BUF failed");

    // The buffer and its mapping go with the fd.
    void *p = mmap(nullptr, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc.out.mapping_offset);
    if (p == MAP_FAILED)
        throw_system_error("mmap of the DMA buffer failed");
    std::unique_ptr<void, void (*)(void *)> mapping(p, [](void *m) { munmap(m, SIZE); });

    uint8_t *bytes = static_cast<uint8_t *>(p);
    for (uint32_t i = 0; i < SIZE; i++)
        bytes[i] = static_cast<uint8_t>(RNG());

    tenstorrent_dma_desc d = make_desc(alloc.out.physical_address + 0x1000, data, 0x1000, SIZE - 0x1000);

    expect_result(dma_write(fd, &d, 1, work.id()), 0, "from a DMA buffer to its end");
    verify_device_data(fd, t, t.region(0) + 0x1000, bytes + 0x1000, SIZE - 0x1000);

    d = make_desc(alloc.out.physical_address + SIZE, data, 0, 256);
    expect_rejected(fd, &d, 1, work.id(), -EFAULT, 0, "from past the end of a DMA buffer");

    d = make_desc(alloc.out.physical_address + SIZE - 4, data, 0, 8);
    expect_rejected(fd, &d, 1, work.id(), -EFAULT, 0, "running off the end of a DMA buffer");
}

// While another thread is inside a long DMA_WRITE, the fd's pinnings and
// windows are busy.
void VerifyDmaBusyInFlight(const EnumeratedDevice &dev, const Target &t)
{
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    PinnedBuffer src(fd, WINDOW_SIZE);
    Window work(fd);
    Window data(fd, t, t.region(0));
    Window spare(fd, t, t.region(1));

    // The most descriptors a request takes, each a whole window.
    std::vector<tenstorrent_dma_desc> descs(TENSTORRENT_DMA_MAX_DESCS, make_desc(src.iova(), data, 0, WINDOW_SIZE));
    bool seen = false;

    // One long call at a time. CONFIGURE_TLB, harmless if it gets in, says
    // when the call is in flight; UNPIN_PAGES and FREE_TLB must then fail
    // too, unless the call ended meanwhile, in which case try again.
    for (int attempt = 0; attempt < 10 && !seen; attempt++) {
        std::atomic<bool> done{false};
        int result = 0;

        std::thread writer([&] {
            result = dma_write(fd, descs.data(), descs.size(), work.id());
            done = true;
        });

        bool busy = false;
        while (!done && !busy)
            busy = spare.configure(t, t.region(2)) != 0 && errno == EBUSY;

        int unpin_r = 0, unpin_e = 0, free_r = 0, free_e = 0;
        if (busy) {
            unpin_r = src.unpin();
            unpin_e = errno;
            free_r = spare.release();
            free_e = errno;
        }
        bool still_running = !done;

        writer.join();
        expect_result(result, 0, "of a long request");

        if (busy && still_running) {
            if (unpin_r == 0 || unpin_e != EBUSY)
                THROW_TEST_FAILURE("UNPIN_PAGES with DMA in flight did not fail with EBUSY");
            if (free_r == 0 || free_e != EBUSY)
                THROW_TEST_FAILURE("FREE_TLB with DMA in flight did not fail with EBUSY");
            seen = true;
        } else if (busy && (unpin_r == 0 || free_r == 0)) {
            // The call ended between the checks and something was released; nothing left to test with.
            THROW_TEST_FAILURE("DMA_WRITE ended too soon to test EBUSY");
        }
    }

    if (!seen)
        THROW_TEST_FAILURE("CONFIGURE_TLB, UNPIN_PAGES and FREE_TLB were never seen to fail with EBUSY during DMA");

    if (spare.configure(t, t.region(2)) != 0)
        THROW_TEST_FAILURE("CONFIGURE_TLB failed after the DMA finished");
    if (spare.release() != 0)
        THROW_TEST_FAILURE("FREE_TLB failed after the DMA finished");
    if (src.unpin() != 0)
        THROW_TEST_FAILURE("UNPIN_PAGES failed after the DMA finished");
}

// A link reset stops DMA and leaves the chip running, so nothing but the reset
// itself can turn DMA back on. The fd that asks for the reset stays current.
void VerifyDmaAfterLinkReset(const EnumeratedDevice &dev, const Target &t)
{
    constexpr uint32_t SIZE = 4096;
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();
    PinnedBuffer src(fd, SIZE);

    tenstorrent_reset_device reset{};
    reset.in.output_size_bytes = sizeof(reset.out);
    reset.in.flags = TENSTORRENT_RESET_DEVICE_RESET_PCIE_LINK;

    if (ioctl(fd, TENSTORRENT_IOCTL_RESET_DEVICE, &reset) != 0)
        throw_system_error("RESET_DEVICE failed");
    if (reset.out.result != 0) {
        // No upstream bridge to reset the link through, as in some VMs.
        std::cout << "Skipping DMA_WRITE after a PCIe link reset on " << dev.path << ": the reset failed.\n";
        return;
    }

    Window work(fd);
    Window data(fd, t, t.region(0));
    tenstorrent_dma_desc d = make_desc(src.iova(), data, 0x1000, SIZE);

    expect_result(dma_write(fd, &d, 1, work.id()), 0, "after a PCIe link reset");
    verify_device_data(fd, t, t.region(0) + 0x1000, src.bytes(), SIZE);
}

bool dma_available(const EnumeratedDevice &dev)
{
    DevFd dev_fd(dev.path);
    tenstorrent_get_device_info info{};

    info.in.output_size_bytes = sizeof(info.out);
    if (ioctl(dev_fd.get(), TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info) != 0)
        throw_system_error("GET_DEVICE_INFO failed");

    return info.out.flags & TENSTORRENT_DEVICE_INFO_DMA_WRITE;
}

} // namespace

void TestDmaWrite(const EnumeratedDevice &dev)
{
    if (dev.type != Blackhole)
        return;

    if (!dev.iommu_translated) {
        std::cout << "Skipping DMA_WRITE tests on " << dev.path << ": they need an IOMMU.\n";
        return;
    }

    if (!dma_available(dev)) {
        std::cout << "Skipping DMA_WRITE tests on " << dev.path << ": the device can't do DMA.\n";
        return;
    }

    Target t = pick_target(dev);

    VerifyDmaWriteManyWindows(dev, t);
    VerifyDmaWriteFromDmaBuf(dev, t);
    VerifyDmaWriteRejected(dev, t);
    VerifyDmaBusyInFlight(dev, t);
    VerifyDmaAfterLinkReset(dev, t);
}
