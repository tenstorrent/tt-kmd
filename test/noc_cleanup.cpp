// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Verify that SET_NOC_CLEANUP still ignores its reserved field, rejects
// flags and any other argsz, and that its write lands on close().
// Verify that SET_NOC_CLEANUP2 rejects unknown flags, an out-of-range index,
// a misaligned wait_addr, a wait_value of 0xFFFFFFFF, wait fields without
// WAIT and the old argsz.
// Verify that close() of a killed process blocks until every WAIT action is
// acknowledged, keeping the fd's pinned pages until then; that its writes
// land before it waits; and that only wait_value acknowledges.
// Verify that an unacknowledged action makes close() give up after
// noc_cleanup_timeout_ms and release the pages.
// Verify that an all-ones read makes close() give up at once.
// Verify that close() neither writes nor waits if the device was reset since
// the fd was opened.  TestNocCleanupReset resets the device, and runs only if
// allowed (ttkmd_test --reset).

#include <chrono>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <errno.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "reset.h"
#include "test_failure.h"
#include "tlbs.h"
#include "util.h"

namespace
{

using Clock = std::chrono::steady_clock;

constexpr uint32_t cleanup_data = 0xC1EA0001;	// Written by close()
constexpr uint32_t attached = 0xA77AC4ED;	// Before the acknowledgement
constexpr uint32_t freed = 0xF2EED000;		// wait_value: the acknowledgement
constexpr size_t pin_size = 16 << 20;
constexpr auto still_blocked = std::chrono::milliseconds(300);

struct Target
{
    uint32_t x, y;
    uint64_t addr;	// Cleanup write; the acknowledgement is polled at addr + 4.
};

// Three distinct tiles on Blackhole (Tensix L1), three words in DRAM on
// Wormhole.
std::vector<Target> targets(const EnumeratedDevice &dev)
{
    if (dev.type == Blackhole)
        return { { 1, 2, 0x170000 }, { 2, 2, 0x170000 }, { 3, 2, 0x170000 } };

    return { { 0, 0, 0x1000 }, { 0, 0, 0x2000 }, { 0, 0, 0x3000 } };
}

void write32(const EnumeratedDevice &dev, const Target &t, uint64_t offset, uint32_t value)
{
    DevFd fd(dev.path);
    TlbWindow2M tlb(fd.get(), t.x, t.y, t.addr + offset);
    tlb.write32(0, value);
}

uint32_t read32(const EnumeratedDevice &dev, const Target &t, uint64_t offset)
{
    DevFd fd(dev.path);
    TlbWindow2M tlb(fd.get(), t.x, t.y, t.addr + offset);
    return tlb.read32(0);
}

// Pages held by FOLL_PIN anywhere in the system.
long pinned_pages()
{
    long acquired = -1, released = -1;
    std::ifstream vmstat("/proc/vmstat");
    std::string key;
    long value;

    while (vmstat >> key >> value) {
        if (key == "nr_foll_pin_acquired")
            acquired = value;
        else if (key == "nr_foll_pin_released")
            released = value;
    }

    if (acquired < 0 || released < 0)
        THROW_TEST_FAILURE("nr_foll_pin_* missing from /proc/vmstat");

    return acquired - released;
}

// Other processes pin and unpin too, so the buffer counts as pinned while
// more than half of its pages are.
bool still_pinned(long pins_before)
{
    return pinned_pages() - pins_before > long(pin_size / getpagesize() / 2);
}

unsigned int timeout_ms()
{
    return std::stoul(read_file("/sys/module/tenstorrent/parameters/noc_cleanup_timeout_ms"));
}

int set_noc_cleanup(int fd, tenstorrent_set_noc_cleanup nc)
{
    return ioctl(fd, TENSTORRENT_IOCTL_SET_NOC_CLEANUP, &nc) == 0 ? 0 : errno;
}

int set_noc_cleanup2(int fd, tenstorrent_set_noc_cleanup2 nc)
{
    return ioctl(fd, TENSTORRENT_IOCTL_SET_NOC_CLEANUP2, &nc) == 0 ? 0 : errno;
}

tenstorrent_set_noc_cleanup2 wait_action(uint32_t index, const Target &t)
{
    tenstorrent_set_noc_cleanup2 nc{};
    nc.argsz = sizeof(nc);
    nc.flags = TENSTORRENT_NOC_CLEANUP_WAIT;
    nc.enabled = 1;
    nc.x = t.x;
    nc.y = t.y;
    nc.index = index;
    nc.addr = t.addr;
    nc.data = cleanup_data;
    nc.wait_addr = t.addr + 4;
    nc.wait_value = freed;
    return nc;
}

void VerifyOldIoctl(const EnumeratedDevice &dev)
{
    Target t = targets(dev)[0];
    write32(dev, t, 0, 0);

    {
        DevFd fd(dev.path);
        tenstorrent_set_noc_cleanup nc{};
        nc.argsz = sizeof(nc);
        nc.enabled = 1;
        nc.x = t.x;
        nc.y = t.y;
        nc.reserved0 = 0xFFFFFFFF;	// Never checked.
        nc.addr = t.addr;
        nc.data = cleanup_data;

        nc.flags = TENSTORRENT_NOC_CLEANUP_WAIT;
        if (set_noc_cleanup(fd.get(), nc) != EINVAL)
            THROW_TEST_FAILURE("SET_NOC_CLEANUP accepted a flag");
        nc.flags = 0;

        nc.argsz = sizeof(tenstorrent_set_noc_cleanup2);
        if (set_noc_cleanup(fd.get(), nc) != EINVAL)
            THROW_TEST_FAILURE("SET_NOC_CLEANUP accepted the SET_NOC_CLEANUP2 argsz");
        nc.argsz = sizeof(nc);

        if (set_noc_cleanup(fd.get(), nc) != 0)
            THROW_TEST_FAILURE("SET_NOC_CLEANUP rejected a valid action");
    }

    if (read32(dev, t, 0) != cleanup_data)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP write did not land");
}

void VerifyBadArgs(const EnumeratedDevice &dev)
{
    Target t = targets(dev)[0];
    DevFd fd(dev.path);
    tenstorrent_set_noc_cleanup2 nc;

    nc = wait_action(0, t);
    if (set_noc_cleanup2(fd.get(), nc) != 0)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 rejected a valid WAIT action");

    nc = wait_action(0, t);
    nc.flags = 2;
    if (set_noc_cleanup2(fd.get(), nc) != EINVAL)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 accepted an unknown flag");

    nc = wait_action(TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES, t);
    if (set_noc_cleanup2(fd.get(), nc) != EINVAL)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 accepted an out-of-range index");

    nc = wait_action(0, t);
    nc.wait_addr += 2;
    if (set_noc_cleanup2(fd.get(), nc) != EINVAL)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 accepted a misaligned wait_addr");

    nc = wait_action(0, t);
    nc.wait_value = 0xFFFFFFFF;
    if (set_noc_cleanup2(fd.get(), nc) != EINVAL)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 accepted a wait_value of 0xFFFFFFFF");

    nc = wait_action(0, t);
    nc.flags = 0;
    if (set_noc_cleanup2(fd.get(), nc) != EINVAL)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 accepted wait fields without WAIT");

    nc = wait_action(0, t);
    nc.argsz = sizeof(tenstorrent_set_noc_cleanup);
    if (set_noc_cleanup2(fd.get(), nc) != EINVAL)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 accepted the SET_NOC_CLEANUP argsz");

    // Leave nothing for close() to wait on.
    nc = wait_action(0, t);
    nc.enabled = 0;
    if (set_noc_cleanup2(fd.get(), nc) != 0)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 failed to clear an action");
}

// A process that registers a WAIT action on each of targets, plus a plain
// action on extra if given, pins pin_size bytes, and then waits to be killed.
class Client
{
    pid_t pid = -1;

public:
    Client(const EnumeratedDevice &dev, const std::vector<Target> &waits, const Target *extra = nullptr)
    {
        int ready[2];
        if (pipe(ready) != 0)
            THROW_TEST_FAILURE("pipe failed");

        pid = fork();
        if (pid < 0)
            THROW_TEST_FAILURE("fork failed");

        if (pid == 0) {
            close(ready[0]);
            DevFd fd(dev.path);
            char ok = 0;

            for (uint32_t i = 0; i < waits.size(); i++)
                if (set_noc_cleanup2(fd.get(), wait_action(i, waits[i])) != 0)
                    _exit(1);

            if (extra) {
                tenstorrent_set_noc_cleanup2 nc{};
                nc.argsz = sizeof(nc);
                nc.enabled = 1;
                nc.x = extra->x;
                nc.y = extra->y;
                nc.index = TENSTORRENT_NOC_CLEANUP_MAX_ENTRIES - 1;
                nc.addr = extra->addr;
                nc.data = cleanup_data;
                if (set_noc_cleanup2(fd.get(), nc) != 0)
                    _exit(1);
            }

            void *buf = mmap(nullptr, pin_size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
            tenstorrent_pin_pages pin{};
            pin.in.output_size_bytes = sizeof(pin.out);
            pin.in.virtual_address = reinterpret_cast<uintptr_t>(buf);
            pin.in.size = pin_size;
            if (buf == MAP_FAILED || ioctl(fd.get(), TENSTORRENT_IOCTL_PIN_PAGES, &pin) != 0)
                _exit(1);

            ok = 1;
            if (write(ready[1], &ok, 1) != 1)
                _exit(1);
            for (;;)
                pause();
        }

        close(ready[1]);
        char ok = 0;
        bool started = read(ready[0], &ok, 1) == 1 && ok == 1;
        close(ready[0]);
        if (!started) {
            waitpid(pid, nullptr, 0);
            THROW_TEST_FAILURE("Client failed to register its actions and pin");
        }
    }

    ~Client()
    {
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    }

    void kill9() { kill(pid, SIGKILL); }

    // True once the process has exited, which is after its fds are released.
    bool exited()
    {
        if (pid < 0)
            return true;
        if (waitpid(pid, nullptr, WNOHANG) != pid)
            return false;
        pid = -1;
        return true;
    }

    // Time until exited(), polling every 50 us; gives up after limit.
    std::chrono::microseconds time_to_exit(std::chrono::milliseconds limit)
    {
        auto start = Clock::now();
        while (!exited()) {
            if (Clock::now() - start > limit)
                THROW_TEST_FAILURE("Client did not exit");
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    }
};

void expect_blocked(Client &client, long pins_before, const char *what)
{
    std::this_thread::sleep_for(still_blocked);
    if (client.exited())
        THROW_TEST_FAILURE(std::string("close() returned ") + what);
    if (!still_pinned(pins_before))
        THROW_TEST_FAILURE(std::string("Pages unpinned ") + what);
}

// Kill a client waiting on every target, acknowledge the targets one at a
// time, and check that it exits only after the last.
void VerifyWaitAcknowledged(const EnumeratedDevice &dev, size_t n)
{
    std::vector<Target> ts = targets(dev);
    ts.resize(n);
    Target extra = ts[0];
    extra.addr += 8;

    for (auto &t : ts) {
        write32(dev, t, 0, 0);
        write32(dev, t, 4, attached);
    }
    write32(dev, extra, 0, 0);

    long pins_before = pinned_pages();
    Client client(dev, ts, &extra);
    client.kill9();

    expect_blocked(client, pins_before, "before any acknowledgement");

    // The writes come before the wait.
    for (auto &t : ts)
        if (read32(dev, t, 0) != cleanup_data)
            THROW_TEST_FAILURE("Cleanup write did not land before the wait");
    if (read32(dev, extra, 0) != cleanup_data)
        THROW_TEST_FAILURE("Plain cleanup write did not land");

    // A change to anything but wait_value, such as a new client's attach,
    // is no acknowledgement.
    write32(dev, ts[0], 4, attached + 1);
    expect_blocked(client, pins_before, "on a value other than wait_value");

    for (size_t i = 0; i + 1 < ts.size(); i++) {
        write32(dev, ts[i], 4, freed);
        expect_blocked(client, pins_before, "before the last acknowledgement");
    }

    // The acknowledgement goes through the parent's own TLB window, opened
    // before the clock starts.
    DevFd fd(dev.path);
    TlbWindow2M tlb(fd.get(), ts.back().x, ts.back().y, ts.back().addr + 4);
    tlb.write32(0, freed);
    auto t = client.time_to_exit(std::chrono::milliseconds(timeout_ms() + 1000));

    if (still_pinned(pins_before))
        THROW_TEST_FAILURE("Pages still pinned after the acknowledgement");

    std::cout << "NOC cleanup: " << n << " WAIT action(s) acknowledged, close() returned "
              << t.count() << " us after the last\n";
}

// Kill a client whose acknowledgement never comes.
void VerifyTimeout(const EnumeratedDevice &dev)
{
    Target t = targets(dev)[0];

    write32(dev, t, 4, attached);

    long pins_before = pinned_pages();
    auto start = Clock::now();
    {
        Client client(dev, { t });
        start = Clock::now();
        client.kill9();
        client.time_to_exit(std::chrono::milliseconds(timeout_ms() + 5000));
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();

    if (ms < long(timeout_ms()))
        THROW_TEST_FAILURE("close() gave up before noc_cleanup_timeout_ms");
    if (still_pinned(pins_before))
        THROW_TEST_FAILURE("Pages still pinned after close() gave up");

    std::cout << "NOC cleanup: unacknowledged close() returned after " << ms << " ms\n";
}

// Kill a client whose wait_addr reads all-ones, as from an unreachable device.
void VerifyUnreachable(const EnumeratedDevice &dev)
{
    Target t = targets(dev)[0];

    write32(dev, t, 4, 0xFFFFFFFF);

    long pins_before = pinned_pages();
    auto start = Clock::now();
    {
        Client client(dev, { t });
        start = Clock::now();
        client.kill9();
        client.time_to_exit(std::chrono::milliseconds(timeout_ms() + 5000));
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();

    if (ms >= long(timeout_ms()) / 2)
        THROW_TEST_FAILURE("close() kept polling after an all-ones read");
    if (still_pinned(pins_before))
        THROW_TEST_FAILURE("Pages still pinned after an all-ones read");

    std::cout << "NOC cleanup: all-ones close() returned after " << ms << " ms\n";
}

// Close an fd that was opened, and registered a WAIT action, before a reset.
void VerifyReset(const EnumeratedDevice &dev)
{
    Target t = targets(dev)[0];
    EnumeratedDevice after = dev;

    auto old_fd = std::make_unique<DevFd>(dev.path);
    if (set_noc_cleanup2(old_fd->get(), wait_action(0, t)) != 0)
        THROW_TEST_FAILURE("SET_NOC_CLEANUP2 rejected a valid WAIT action");

    {
        DevFd resetter(dev.path);
        after.path = ResetDevice(dev, resetter.get());
    }

    // The old fd's power vote ended with the reset.  Without another, a
    // cleanup write that should not happen would hang the device.
    DevFd powered(after.path);

    write32(after, t, 0, 0);
    write32(after, t, 4, attached);

    auto start = Clock::now();
    old_fd.reset();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();

    if (read32(after, t, 0) != 0)
        THROW_TEST_FAILURE("close() of a pre-reset fd performed its cleanup write");
    if (ms >= long(timeout_ms()))
        THROW_TEST_FAILURE("close() of a pre-reset fd waited for an acknowledgement");

    std::cout << "NOC cleanup: pre-reset close() returned after " << ms << " ms\n";
}

} // namespace

void TestNocCleanup(const EnumeratedDevice &dev)
{
    VerifyOldIoctl(dev);
    VerifyBadArgs(dev);

    // The remaining cases pin 16 MiB, which without an IOMMU must be
    // physically contiguous and almost never is.
    if (!dev.iommu_translated)
    {
        std::cout << "IOMMU translation is not enabled, NOC cleanup wait tests skipped.\n";
        return;
    }

    VerifyWaitAcknowledged(dev, 1);
    VerifyWaitAcknowledged(dev, 3);
    VerifyTimeout(dev);
    VerifyUnreachable(dev);
}

// Resets the device.  The caller's paths to it may be stale afterwards.
void TestNocCleanupReset(const EnumeratedDevice &dev)
{
    VerifyReset(dev);
}
