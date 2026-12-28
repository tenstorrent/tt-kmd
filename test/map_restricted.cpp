// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests that mmap is refused on every fd while the device is restricted
// between a reset and POST_RESET.
// Resets the device, so it runs only if allowed (ttkmd_test --reset).

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <string>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "reset.h"
#include "test_failure.h"

namespace
{

constexpr uint64_t BAR0_UC_OFFSET = 0;
constexpr size_t TWO_MEG = 1 << 21;

// Maps one page at offset and unmaps it again.  Returns 0, or the errno mmap
// failed with.
int try_map(int fd, uint64_t offset)
{
    size_t page = sysconf(_SC_PAGESIZE);
    void *p = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
    if (p == MAP_FAILED)
        return errno;

    munmap(p, page);
    return 0;
}

} // namespace

// Resets the device.  The caller's paths to it may be stale afterwards.
void TestMapRestricted(const EnumeratedDevice &dev)
{
    DevFd resetter(dev.path);

    // The resetter's fd keeps its TLB windows across the reset.  Not every
    // device has windows to allocate.
    tenstorrent_allocate_tlb tlb{};
    tlb.in.size = TWO_MEG;
    bool have_tlb = ioctl(resetter.get(), TENSTORRENT_IOCTL_ALLOCATE_TLB, &tlb) == 0;

    // Between USER_RESET and POST_RESET no fd can mmap the device.
    if (!reset_ioctl(resetter.get(), TENSTORRENT_RESET_DEVICE_USER_RESET))
        THROW_TEST_FAILURE("USER_RESET failed");

    DevFd fresh(dev.path);
    if (try_map(fresh.get(), BAR0_UC_OFFSET) != ENODEV)
        THROW_TEST_FAILURE("A new fd can mmap a BAR of a restricted device");

    if (try_map(resetter.get(), BAR0_UC_OFFSET) != ENODEV)
        THROW_TEST_FAILURE("The resetter's fd can mmap a BAR of a restricted device");

    if (have_tlb && try_map(resetter.get(), tlb.out.mmap_offset_uc) != ENODEV)
        THROW_TEST_FAILURE("The resetter's fd can mmap a TLB window of a restricted device");

    // USER_RESET only marks the device for a reset, so reset it for real to
    // lift the restriction.
    DevFd after(ResetDevice(dev, fresh.get()));
    if (try_map(after.get(), BAR0_UC_OFFSET) != 0)
        THROW_TEST_FAILURE("mmap of a BAR failed after the reset");
}
