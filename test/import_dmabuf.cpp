// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// IMPORT_DMABUF: one device maps a TLB window another device exported with
// EXPORT_TLB_DMABUF.

#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <iostream>
#include <vector>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "test_failure.h"
#include "tlbs.h"

namespace
{

uint32_t allocate_window(int fd)
{
    tenstorrent_allocate_tlb alloc{};
    alloc.in.size = TWO_MEG;
    if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &alloc) != 0)
        THROW_TEST_FAILURE("Failed to allocate TLB window");
    return alloc.out.id;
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

    int dmabuf_fd = export_window(target_fd.get(), allocate_window(target_fd.get()));

    tenstorrent_import_dmabuf imp;
    int ret = try_import(init_fd.get(), dmabuf_fd, &imp);
    close(dmabuf_fd);
    if (ret != 0)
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
    int dmabuf_fd = export_window(fd.get(), allocate_window(fd.get()));
    tenstorrent_import_dmabuf imp{};

    imp.argsz = sizeof(imp) + 1;
    imp.dmabuf_fd = dmabuf_fd;
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_IMPORT_DMABUF, &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted a bad argsz");

    imp.argsz = sizeof(imp);
    imp.flags = 1;
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_IMPORT_DMABUF, &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted nonzero flags");

    // A device reaching its own BAR through its PCIe core is not peer-to-peer.
    if (try_import(fd.get(), dmabuf_fd, &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted the device's own export");

    if (try_import(fd.get(), fd.get(), &imp) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("IMPORT_DMABUF accepted a non-dma-buf fd");

    close(dmabuf_fd);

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
            int dmabuf_fd = export_window(owner.get(), allocate_window(owner.get()));
            int ret = try_import(init_fd.get(), dmabuf_fd, &imp);
            close(dmabuf_fd);
            if (ret != 0)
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

// Drivers without the ioctl reject it with EINVAL, kernels before 5.8 with
// EOPNOTSUPP; a supporting driver reports an unknown id with ENOENT.
bool import_supported(const EnumeratedDevice &dev)
{
    DevFd fd(dev.path);
    tenstorrent_unimport_dmabuf unimp{};
    unimp.argsz = sizeof(unimp);
    errno = 0;
    if (ioctl(fd.get(), TENSTORRENT_IOCTL_UNIMPORT_DMABUF, &unimp) == -1 && (errno == EINVAL || errno == EOPNOTSUPP))
        return false;
    if (errno != ENOENT)
        THROW_TEST_FAILURE("UNIMPORT_DMABUF of an unknown id did not fail with ENOENT");
    return true;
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
}
