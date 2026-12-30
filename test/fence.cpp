// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests RESET_DEVICE_FENCE: reporting a chip as hung cuts every process off
// from it until it is reset, and the driver says so in the kernel log, in
// sysfs, and with a uevent.
// Fences and resets the device, so it runs only if allowed (ttkmd_test --reset).

#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <iostream>
#include <string>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "reset.h"
#include "test_failure.h"
#include "tlbs.h"
#include "util.h"

namespace
{

constexpr uint64_t BAR0_UC_OFFSET = 0;

sigjmp_buf bus_error;

void on_sigbus(int)
{
    siglongjmp(bus_error, 1);
}

// Whether reading *p raises SIGBUS.
bool faults(const volatile uint32_t *p)
{
    struct sigaction sa{}, old{};
    sa.sa_handler = on_sigbus;
    sigaction(SIGBUS, &sa, &old);

    bool faulted = sigsetjmp(bus_error, 1) != 0;
    if (!faulted) {
        uint32_t value = *p;
        (void)value;
    }

    sigaction(SIGBUS, &old, nullptr);
    return faulted;
}

bool get_device_info(int fd)
{
    tenstorrent_get_device_info info{};
    info.in.output_size_bytes = sizeof(info.out);

    return ioctl(fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info) == 0;
}

// Exports a TLB window of the device as a dma-buf. Returns -1 if it cannot:
// not every device has windows to allocate, and kernels before 5.8 cannot
// export them.
int export_tlb_window(int fd)
{
    tenstorrent_allocate_tlb tlb{};
    tlb.in.size = TWO_MEG;
    if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &tlb) != 0)
        return -1;

    tenstorrent_export_tlb_dmabuf exp{};
    exp.argsz = sizeof(exp);
    exp.tlb_id = tlb.out.id;
    return ioctl(fd, TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF, &exp) == 0 ? exp.fd : -1;
}

// The device's fenced attribute. Found by PCI address, since a reset may bring
// the device back under another number.
std::string fenced_attr(const std::string &bdf)
{
    auto dirs = list_dir_full_path("/sys/bus/pci/devices/" + bdf + "/tenstorrent");
    if (dirs.size() != 1)
        THROW_TEST_FAILURE("Expected one tenstorrent device at " + bdf);

    return read_file(dirs[0] + "/fenced");
}

// Whether a change uevent for the device at bdf is waiting on the socket.
bool saw_change_uevent(int sock, const std::string &bdf)
{
    char buf[4096];
    pollfd pfd{sock, POLLIN, 0};

    while (poll(&pfd, 1, 1000) > 0) {
        ssize_t n = recv(sock, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            break;
        buf[n] = '\0';

        // A kernel uevent starts with "<action>@<devpath>".
        std::string head(buf);
        if (head.rfind("change@", 0) == 0 && head.find("/" + bdf + "/tenstorrent/") != std::string::npos)
            return true;
    }

    return false;
}

// Whether the kernel log has, past where kmsg is positioned, a report that
// this process fenced the device at bdf.
bool logged(int kmsg, const std::string &bdf)
{
    std::string pid = "(pid " + std::to_string(getpid()) + ")";
    char buf[1024];
    ssize_t n;

    // Each read returns one record. EPIPE means a record was overwritten
    // before it was read, and the next read carries on.
    while ((n = read(kmsg, buf, sizeof(buf) - 1)) > 0 || (n < 0 && errno == EPIPE)) {
        if (n < 0)
            continue;

        std::string record(buf, n);
        if (record.find(bdf + ": Reported hung by") != std::string::npos
            && record.find(pid) != std::string::npos)
            return true;
    }

    return false;
}

} // namespace

// Resets the device. The caller's paths to it may be stale afterwards.
void TestFence(const EnumeratedDevice &dev)
{
    std::string bdf = dev.location.format();
    size_t page = page_size();

    DevFd old_fd(dev.path);
    void *mapping = mmap(nullptr, page, PROT_READ, MAP_SHARED, old_fd.get(), BAR0_UC_OFFSET);
    if (mapping == MAP_FAILED)
        THROW_TEST_FAILURE("mmap of a BAR failed");

    // An exported TLB window makes a reset fail with EBUSY, but not FENCE.
    int dmabuf = export_tlb_window(old_fd.get());
    if (dmabuf < 0)
        std::cout << "Skipping the fence dma-buf check: cannot export a TLB window\n";

    sockaddr_nl addr{};
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = 1; // Kernel uevents
    int uevents = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (uevents < 0 || bind(uevents, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        THROW_TEST_FAILURE("Could not listen for uevents");

    // Only root can read the kernel log on most systems.
    int kmsg = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (kmsg >= 0)
        lseek(kmsg, 0, SEEK_END);
    else
        std::cout << "Skipping the fence log check: cannot read /dev/kmsg\n";

    DevFd reporter(dev.path);
    if (!reset_ioctl(reporter.get(), TENSTORRENT_RESET_DEVICE_FENCE))
        THROW_TEST_FAILURE("FENCE failed");

    // Every earlier fd is invalid and every mapping faults.
    if (get_device_info(old_fd.get()) || errno != ENODEV)
        THROW_TEST_FAILURE("An fd from before the fence did not fail with ENODEV");

    if (!faults(static_cast<const volatile uint32_t *>(mapping)))
        THROW_TEST_FAILURE("A mapping from before the fence can still be read");
    munmap(mapping, page);

    // The device can still be opened, to identify and reset it only. The
    // rest of what a restricted device refuses is map_restricted.cpp's.
    DevFd fresh(dev.path);
    if (!get_device_info(fresh.get()))
        THROW_TEST_FAILURE("GET_DEVICE_INFO failed on a fenced device");

    if (mmap(nullptr, page, PROT_READ, MAP_SHARED, fresh.get(), BAR0_UC_OFFSET) != MAP_FAILED || errno != ENODEV)
        THROW_TEST_FAILURE("A new fd can mmap a BAR of a fenced device");

    // The fence holds until a reset: POST_RESET alone does not lift it.
    if (reset_ioctl(fresh.get(), TENSTORRENT_RESET_DEVICE_POST_RESET))
        THROW_TEST_FAILURE("POST_RESET lifted the fence without a reset");

    // A second report changes nothing, so the first reporter's fd stays valid.
    if (!reset_ioctl(fresh.get(), TENSTORRENT_RESET_DEVICE_FENCE))
        THROW_TEST_FAILURE("FENCE failed on a device that is already fenced");

    if (!get_device_info(reporter.get()))
        THROW_TEST_FAILURE("A second FENCE invalidated the first reporter's fd");

    if (fenced_attr(bdf) != "1\n")
        THROW_TEST_FAILURE("The fenced attribute does not read 1 on a fenced device");

    if (!saw_change_uevent(uevents, bdf))
        THROW_TEST_FAILURE("No change uevent for the fenced device");
    close(uevents);

    if (kmsg >= 0) {
        if (!logged(kmsg, bdf))
            THROW_TEST_FAILURE("The kernel log does not name the device and the reporter");
        close(kmsg);
    }

    // A reset lifts the fence, once nothing is exported.
    if (dmabuf >= 0)
        close(dmabuf);

    DevFd after(ResetDevice(dev, fresh.get()));
    if (fenced_attr(bdf) != "0\n")
        THROW_TEST_FAILURE("The fenced attribute does not read 0 after the reset");

    void *p = mmap(nullptr, page, PROT_READ, MAP_SHARED, after.get(), BAR0_UC_OFFSET);
    if (p == MAP_FAILED)
        THROW_TEST_FAILURE("mmap of a BAR failed after the reset");
    munmap(p, page);
}
