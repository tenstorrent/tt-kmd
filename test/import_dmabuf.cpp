// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// IMPORT_DMABUF: one device maps a TLB window another device exported with
// EXPORT_TLB_DMABUF, and moves data through it.

#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "test_failure.h"
#include "tlbs.h"

std::string ResetDevice(const EnumeratedDevice &dev, int fd);

namespace
{

class DmabufFd
{
    int fd;

public:
    explicit DmabufFd(int fd) : fd(fd) {}
    DmabufFd(const DmabufFd &) = delete;
    DmabufFd &operator=(const DmabufFd &) = delete;
    ~DmabufFd() { close(fd); }
    int get() const { return fd; }
};

uint32_t allocate_window(int fd)
{
    tenstorrent_allocate_tlb alloc{};
    alloc.in.size = TWO_MEG;
    if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &alloc) != 0)
        THROW_TEST_FAILURE("Failed to allocate TLB window");
    return alloc.out.id;
}

void aim_window(int fd, uint32_t tlb_id, uint16_t x, uint16_t y, uint64_t addr)
{
    tenstorrent_configure_tlb cfg{};
    cfg.in.id = tlb_id;
    cfg.in.config.addr = addr;
    cfg.in.config.x_end = x;
    cfg.in.config.y_end = y;
    if (ioctl(fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &cfg) != 0)
        THROW_TEST_FAILURE("Failed to configure TLB window");
}

int export_window(int fd, uint32_t tlb_id)
{
    tenstorrent_export_tlb_dmabuf exp{};
    exp.argsz = sizeof(exp);
    exp.tlb_id = tlb_id;
    if (ioctl(fd, TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF, &exp) != 0)
        THROW_TEST_FAILURE("Failed to export TLB window as dma-buf");
    return exp.fd;
}

// Returns the ioctl result; on success the import is in *out.
int try_import(int fd, int dmabuf_fd, tenstorrent_import_dmabuf *out)
{
    tenstorrent_import_dmabuf imp{};
    imp.argsz = sizeof(imp);
    imp.dmabuf_fd = dmabuf_fd;
    errno = 0;
    int ret = ioctl(fd, TENSTORRENT_IOCTL_IMPORT_DMABUF, &imp);
    *out = imp;
    return ret;
}

int try_unimport(int fd, uint32_t id)
{
    tenstorrent_unimport_dmabuf unimp{};
    unimp.argsz = sizeof(unimp);
    unimp.id = id;
    errno = 0;
    return ioctl(fd, TENSTORRENT_IOCTL_UNIMPORT_DMABUF, &unimp);
}

// Allocates every free 2M window on fd and returns their ids.
std::vector<uint32_t> allocate_all(int fd)
{
    std::vector<uint32_t> ids;
    for (;;) {
        tenstorrent_allocate_tlb alloc{};
        alloc.in.size = TWO_MEG;
        if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &alloc) != 0)
            return ids;
        ids.push_back(alloc.out.id);
    }
}

// Returns how many 2M windows were free on fd, then frees them again.
size_t count_free_windows(int fd)
{
    std::vector<uint32_t> ids = allocate_all(fd);
    for (uint32_t id : ids) {
        tenstorrent_free_tlb free_tlb{};
        free_tlb.in.id = id;
        ioctl(fd, TENSTORRENT_IOCTL_FREE_TLB, &free_tlb);
    }
    return ids.size();
}

void VerifyImportAndUnimport(const EnumeratedDevice &initiator, const EnumeratedDevice &target)
{
    DevFd init_fd(initiator.path);
    DevFd target_fd(target.path);

    DmabufFd dmabuf(export_window(target_fd.get(), allocate_window(target_fd.get())));

    tenstorrent_import_dmabuf imp;
    if (try_import(init_fd.get(), dmabuf.get(), &imp) != 0)
        THROW_TEST_FAILURE("IMPORT_DMABUF of a peer's exported window failed");

    if (imp.dma_address == 0 || imp.size != TWO_MEG)
        THROW_TEST_FAILURE("IMPORT_DMABUF returned a wrong address or size");

    if (try_unimport(init_fd.get(), imp.id) != 0)
        THROW_TEST_FAILURE("UNIMPORT_DMABUF of a live import failed");

    if (try_unimport(init_fd.get(), imp.id) != -1 || errno != ENOENT)
        THROW_TEST_FAILURE("Second UNIMPORT_DMABUF did not fail with ENOENT");
}

void VerifyImportRejectsBadArgs(const EnumeratedDevice &dev)
{
    DevFd fd(dev.path);
    DmabufFd dmabuf(export_window(fd.get(), allocate_window(fd.get())));
    tenstorrent_import_dmabuf imp{};

    imp.argsz = sizeof(imp) + 1;
    imp.dmabuf_fd = dmabuf.get();
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_IMPORT_DMABUF, &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted a bad argsz");

    imp.argsz = sizeof(imp);
    imp.flags = 1;
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_IMPORT_DMABUF, &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted nonzero flags");

    if (try_import(fd.get(), fd.get(), &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted a non-dma-buf fd");

    tenstorrent_unimport_dmabuf unimp{};
    unimp.argsz = sizeof(unimp);
    unimp.reserved = 1;
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_UNIMPORT_DMABUF, &unimp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("UNIMPORT_DMABUF accepted nonzero reserved");
}

// The import keeps the window allocated after the exporting process closes
// both the dma-buf and its device fd. Releasing the import, by UNIMPORT or by
// closing the importer's fd, returns it. Observed through the target's pool.
void VerifyImportHoldsWindow(const EnumeratedDevice &initiator, const EnumeratedDevice &target, bool unimport)
{
    DevFd observer(target.path);
    const size_t free_before = count_free_windows(observer.get());
    size_t free_while_imported;

    {
        DevFd init_fd(initiator.path);
        tenstorrent_import_dmabuf imp;
        {
            DevFd owner(target.path);
            DmabufFd dmabuf(export_window(owner.get(), allocate_window(owner.get())));
            if (try_import(init_fd.get(), dmabuf.get(), &imp) != 0)
                THROW_TEST_FAILURE("IMPORT_DMABUF of a peer's exported window failed");
        }

        free_while_imported = count_free_windows(observer.get());

        if (unimport && try_unimport(init_fd.get(), imp.id) != 0)
            THROW_TEST_FAILURE("UNIMPORT_DMABUF of a live import failed");
    }

    if (free_while_imported != free_before - 1)
        THROW_TEST_FAILURE("Imported window returned to the pool after the exporter closed its fds");

    if (count_free_windows(observer.get()) != free_before)
        THROW_TEST_FAILURE(unimport ? "Window not returned after UNIMPORT_DMABUF"
                                    : "Window not returned after closing the importer's fd");
}

// Kernels before 5.8, and hosts where no IOMMU translates the device's DMA,
// refuse every import with EOPNOTSUPP. Any other failure is a bug.
bool import_supported(const EnumeratedDevice &dev)
{
    DevFd fd(dev.path);
    tenstorrent_unimport_dmabuf unimp{};
    unimp.argsz = sizeof(unimp);
    errno = 0;
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_UNIMPORT_DMABUF, &unimp) == -1 && errno == EOPNOTSUPP)
        return false;
    if (errno != ENOENT)
        THROW_TEST_FAILURE("UNIMPORT_DMABUF of an unknown id did not fail with ENOENT");

    // A device reaching its own BAR through its PCIe core is not peer-to-peer:
    // EINVAL, but only where imports are possible at all.
    DmabufFd dmabuf(export_window(fd.get(), allocate_window(fd.get())));
    tenstorrent_import_dmabuf imp;
    if (try_import(fd.get(), dmabuf.get(), &imp) == -1 && errno == EOPNOTSUPP)
        return false;
    if (errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF of the device's own export did not fail with EINVAL");
    return true;
}

// Polls until addr reads value: peer writes are posted, so a read can get
// ahead of the write it checks.
template <typename Window>
bool reads_within_a_second(Window &window, uint64_t addr, uint32_t value)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (window.read32(addr) != value)
        if (std::chrono::steady_clock::now() > deadline)
            return false;
    return true;
}

// Data moves both ways through an import: the initiator writes into the
// target's DRAM and reads back what the target's host view wrote. The
// initiator reaches the import through its own PCIe tile at the import's bus
// address; NOC addresses below 2^58 skip the PCIe tile's address translation.
void VerifyImportMovesData(const EnumeratedDevice &initiator, const EnumeratedDevice &target)
{
    static constexpr uint64_t DRAM_ADDR = 0x10000000;
    static constexpr uint32_t WORDS = 256;

    const bool translated = is_blackhole_noc_translation_enabled(target);
    const uint16_t pcie_x = translated ? 19 : 2, pcie_y = translated ? 24 : 0;
    const uint16_t dram_x = translated ? 17 : 0, dram_y = translated ? 12 : 0;

    DevFd init_fd(initiator.path);
    DevFd target_fd(target.path);

    uint32_t exported = allocate_window(target_fd.get());
    aim_window(target_fd.get(), exported, dram_x, dram_y, DRAM_ADDR);
    DmabufFd dmabuf(export_window(target_fd.get(), exported));

    tenstorrent_import_dmabuf imp;
    if (try_import(init_fd.get(), dmabuf.get(), &imp) != 0)
        THROW_TEST_FAILURE("IMPORT_DMABUF of a peer's exported window failed");

    TlbWindow2M target_view(target_fd.get(), dram_x, dram_y, DRAM_ADDR);
    TlbWindow2M through_import(init_fd.get(), pcie_x, pcie_y, imp.dma_address);

    for (uint32_t w = 0; w < WORDS; w++)
        target_view.write32(w * 4, 0);
    for (uint32_t w = 0; w < WORDS; w++)
        through_import.write32(w * 4, 0xA5A5A5A5);
    for (uint32_t w = 0; w < WORDS; w++)
        if (!reads_within_a_second(target_view, w * 4, 0xA5A5A5A5))
            THROW_TEST_FAILURE("Write through an import did not reach the exporter's memory");

    for (uint32_t w = 0; w < WORDS; w++)
        target_view.write32(w * 4, 0x5A5A5A5A);
    for (uint32_t w = 0; w < WORDS; w++)
        if (!reads_within_a_second(through_import, w * 4, 0x5A5A5A5A))
            THROW_TEST_FAILURE("Read through an import did not return the exporter's memory");

    if (try_unimport(init_fd.get(), imp.id) != 0)
        THROW_TEST_FAILURE("UNIMPORT_DMABUF of a live import failed");
}

// The IMPORT_REVOKED record for imp among the records fd has not read yet.
bool revoked_event_delivered(int fd, const tenstorrent_import_dmabuf &imp)
{
    std::vector<tenstorrent_event> events(256);
    tenstorrent_read_events r{};
    r.argsz = sizeof(r);
    r.capacity = events.size();
    r.events_ptr = reinterpret_cast<uintptr_t>(events.data());
    if (ioctl(fd, TENSTORRENT_IOCTL_READ_EVENTS, &r) != 0)
        THROW_TEST_FAILURE("READ_EVENTS ioctl failed");

    for (uint32_t i = 0; i < r.count; i++) {
        const tenstorrent_event &e = events[i];
        if (e.type == TENSTORRENT_EVENT_TYPE_IMPORT_REVOKED &&
            e.data[0] == (uint32_t)imp.dma_address && e.data[1] == imp.dma_address >> 32 &&
            e.data[2] == (uint32_t)imp.size && e.data[3] == imp.size >> 32)
            return true;
    }
    return false;
}

// Resetting the exporter revokes the import instead of being refused. The
// importer is told, cannot import the dead dma-buf again, and can still drop
// the dead import.
void VerifyExporterResetRevokes(const EnumeratedDevice &initiator, const EnumeratedDevice &target)
{
    DevFd init_fd(initiator.path);
    DevFd target_fd(target.path);
    DmabufFd dmabuf(export_window(target_fd.get(), allocate_window(target_fd.get())));

    tenstorrent_import_dmabuf imp;
    if (try_import(init_fd.get(), dmabuf.get(), &imp) != 0)
        THROW_TEST_FAILURE("IMPORT_DMABUF of a peer's exported window failed");

    ResetDevice(target, target_fd.get());

    if (!revoked_event_delivered(init_fd.get(), imp))
        THROW_TEST_FAILURE("No IMPORT_REVOKED record after the exporter's reset");

    tenstorrent_import_dmabuf again;
    if (try_import(init_fd.get(), dmabuf.get(), &again) != -1 || errno != ENODEV)
        THROW_TEST_FAILURE("IMPORT_DMABUF of a revoked export did not fail with ENODEV");

    if (try_unimport(init_fd.get(), imp.id) != 0)
        THROW_TEST_FAILURE("UNIMPORT_DMABUF of a revoked import failed");
}

} // namespace

// Imports a window of target into initiator; with one device, target is
// initiator and only the checks that need no peer run.
void TestImportDmabuf(const EnumeratedDevice &initiator, const EnumeratedDevice &target)
{
    if (!import_supported(initiator)) {
        std::cout << "  IMPORT_DMABUF unsupported on this kernel; skipping\n";
        return;
    }

    VerifyImportRejectsBadArgs(initiator);

    if (initiator.location == target.location)
        return;

    VerifyImportAndUnimport(initiator, target);
    VerifyImportHoldsWindow(initiator, target, true);
    VerifyImportHoldsWindow(initiator, target, false);
    if (initiator.type == Blackhole && target.type == Blackhole)
        VerifyImportMovesData(initiator, target);
}

// Resets target. The caller's paths to it may be stale afterwards.
void TestImportDmabufReset(const EnumeratedDevice &initiator, const EnumeratedDevice &target)
{
    if (target.type != Blackhole || !import_supported(initiator)) {
        std::cout << "Skipping import reset test: needs an import into a Blackhole\n";
        return;
    }

    VerifyExporterResetRevokes(initiator, target);
}
