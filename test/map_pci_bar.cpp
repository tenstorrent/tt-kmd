// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// TENSTORRENT_IOCTL_MAP_PCI_BAR checks that need no particular peer hardware:
// - Argument validation: flags, reserved, BAR index, alignment, bus/devfn range, absent function.
// - Refused peers: this device, other Tenstorrent devices, bridges, endpoints with no driver bound.
// - Without CAP_SYS_ADMIN and with p2p_pci_allow empty: every mapping is refused with EPERM, after the
//   argument and peer checks.
// - With CAP_SYS_ADMIN, against any non-Tenstorrent endpoint with a driver and a memory BAR: BAR range checks,
//   a successful mapping, EEXIST for a window already mapped on the fd, ENOSPC past the per-fd cap, and release
//   of the mappings on close.
// The mappings made are never used by the device.

#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>

#include <linux/capability.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ioctl.h"

#include "devfd.h"
#include "enumeration.h"
#include "test_failure.h"
#include "util.h"

namespace
{

constexpr unsigned int kTenstorrentVendor = 0x1E52;
constexpr unsigned int kMaxMappingsPerFd = 16;
constexpr unsigned int kNumStdBars = 6;

struct Bar
{
    std::uint64_t size = 0;
    bool memory = false;	// assigned memory BAR
};

struct PciFunction
{
    PciBusDeviceFunction bdf;
    std::string sysfs;
};

unsigned int ReadHex(const std::string &path)
{
    return std::stoul(read_file(path), nullptr, 16);
}

bool FileExists(const std::string &path)
{
    return access(path.c_str(), F_OK) == 0;
}

unsigned int HeaderType(const std::string &sysfs)
{
    std::ifstream config(sysfs + "/config", std::ios::binary);
    char header[16];
    if (!config.read(header, sizeof(header)))
        THROW_TEST_FAILURE("Could not read config space of " + sysfs);
    return static_cast<unsigned char>(header[14]) & 0x7F;
}

std::vector<Bar> ReadBars(const std::string &sysfs)
{
    const std::uint64_t resource_type_mask = 0x1F00;
    const std::uint64_t resource_mem = 0x200;
    const std::uint64_t resource_unset_or_disabled = 0x30000000;

    std::ifstream resource(sysfs + "/resource");
    std::vector<Bar> bars;
    std::string line;

    while (bars.size() < kNumStdBars && std::getline(resource, line))
    {
        unsigned long long start, end, flags;
        Bar bar;

        if (std::sscanf(line.c_str(), "%llx %llx %llx", &start, &end, &flags) == 3 && end > start)
        {
            bar.size = end - start + 1;
            bar.memory = (flags & resource_type_mask) == resource_mem && !(flags & resource_unset_or_disabled);
        }
        bars.push_back(bar);
    }

    bars.resize(kNumStdBars);
    return bars;
}

std::vector<PciFunction> AllPciFunctions()
{
    std::vector<PciFunction> functions;
    for (const auto &path : list_dir_full_path("/sys/bus/pci/devices"))
    {
        PciBusDeviceFunction bdf;
        if (std::sscanf(basename(path).c_str(), "%x:%x:%x.%u", &bdf.domain, &bdf.bus, &bdf.device,
                        &bdf.function) == 4)
            functions.push_back({bdf, path});
    }
    return functions;
}

tenstorrent_map_pci_bar_in RequestFor(const PciBusDeviceFunction &bdf, unsigned int bar, std::uint64_t offset,
                                      std::uint64_t length)
{
    tenstorrent_map_pci_bar_in in{};
    in.pci_domain = bdf.domain;
    in.pci_bus = bdf.bus;
    in.pci_devfn = (bdf.device << 3) | bdf.function;
    in.bar_index = bar;
    in.bar_offset = offset;
    in.length = length;
    return in;
}

// Returns 0 or the errno.
int MapPciBar(int fd, const tenstorrent_map_pci_bar_in &in, std::uint64_t *dma_address = nullptr)
{
    tenstorrent_map_pci_bar map{};
    map.in = in;

    if (ioctl(fd, TENSTORRENT_IOCTL_MAP_PCI_BAR, &map) != 0)
        return errno;

    if (dma_address)
        *dma_address = map.out.dma_address;
    return 0;
}

void Expect(int fd, const tenstorrent_map_pci_bar_in &in, int expected_errno, const std::string &what)
{
    int err = MapPciBar(fd, in);
    if (err != expected_errno)
        THROW_TEST_FAILURE("MAP_PCI_BAR " + what + ": expected errno " + std::to_string(expected_errno) + ", got "
                           + std::to_string(err) + ".");
}

void DropCapSysAdmin()
{
    __user_cap_header_struct header{};
    __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3]{};

    header.version = _LINUX_CAPABILITY_VERSION_3;
    if (syscall(SYS_capget, &header, data) != 0)
        throw_system_error("capget");

    data[CAP_TO_INDEX(CAP_SYS_ADMIN)].effective &= ~CAP_TO_MASK(CAP_SYS_ADMIN);
    data[CAP_TO_INDEX(CAP_SYS_ADMIN)].permitted &= ~CAP_TO_MASK(CAP_SYS_ADMIN);
    data[CAP_TO_INDEX(CAP_SYS_ADMIN)].inheritable &= ~CAP_TO_MASK(CAP_SYS_ADMIN);
    if (syscall(SYS_capset, &header, data) != 0)
        throw_system_error("capset");
}

// Runs fn in a child process without CAP_SYS_ADMIN.
template <class Fn>
void RunUnprivileged(Fn fn)
{
    pid_t pid = fork();
    if (pid == -1)
        throw_system_error("fork");

    if (pid == 0)
    {
        try
        {
            DropCapSysAdmin();
            fn();
        }
        catch (const std::exception &e)
        {
            std::cerr << e.what() << '\n';
            _exit(1);
        }
        _exit(0);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        throw_system_error("waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        THROW_TEST_FAILURE("Unprivileged MAP_PCI_BAR checks failed.");
}

bool AllowlistEmpty()
{
    std::string allow = read_file("/sys/module/tenstorrent/parameters/p2p_pci_allow");
    return allow.find_first_not_of(" ,\t\n") == std::string::npos;
}

std::optional<PciBusDeviceFunction> AbsentFunction(const PciBusDeviceFunction &near)
{
    for (unsigned int devfn = 0; devfn < 256; devfn++)
    {
        PciBusDeviceFunction bdf{near.domain, near.bus, devfn >> 3, devfn & 7};
        if (!FileExists(sysfs_dir_for_bdf(bdf)))
            return bdf;
    }
    return std::nullopt;
}

void TestArguments(int fd, const PciBusDeviceFunction &self)
{
    unsigned int page = page_size();
    tenstorrent_map_pci_bar_in in;

    in = RequestFor(self, 0, 0, page);
    in.flags = 1;
    Expect(fd, in, EINVAL, "with non-zero flags");

    in = RequestFor(self, 0, 0, page);
    in.reserved = 1;
    Expect(fd, in, EINVAL, "with non-zero reserved");

    Expect(fd, RequestFor(self, kNumStdBars, 0, page), EINVAL, "of BAR 6");
    Expect(fd, RequestFor(self, 0, 0, 0), EINVAL, "of zero length");
    Expect(fd, RequestFor(self, 0, 0, page / 2), EINVAL, "of unaligned length");
    Expect(fd, RequestFor(self, 0, page / 2, page), EINVAL, "at unaligned offset");

    in = RequestFor(self, 0, 0, page);
    in.pci_bus = 0x100;
    Expect(fd, in, EINVAL, "with bus > 0xFF");

    in = RequestFor(self, 0, 0, page);
    in.pci_devfn = 0x100;
    Expect(fd, in, EINVAL, "with devfn > 0xFF");

    auto absent = AbsentFunction(self);
    if (absent)
        Expect(fd, RequestFor(*absent, 0, 0, page), ENODEV, "of absent function " + absent->format());
}

void TestRefusedPeers(int fd, const EnumeratedDevice &dev)
{
    unsigned int page = page_size();

    Expect(fd, RequestFor(dev.location, 0, 0, page), EINVAL, "of this device");

    for (const auto &f : AllPciFunctions())
    {
        if (f.bdf == dev.location)
            continue;

        if (ReadHex(f.sysfs + "/vendor") == kTenstorrentVendor)
            Expect(fd, RequestFor(f.bdf, 0, 0, page), EINVAL, "of Tenstorrent device " + f.bdf.format());
        else if (HeaderType(f.sysfs) != 0)
            Expect(fd, RequestFor(f.bdf, 0, 0, page), EINVAL, "of bridge " + f.bdf.format());
        else if (!FileExists(f.sysfs + "/driver"))
            Expect(fd, RequestFor(f.bdf, 0, 0, page), EINVAL, "of driverless " + f.bdf.format());
    }
}

// A non-Tenstorrent endpoint with a driver bound, and the index of its largest memory BAR.
std::optional<std::pair<PciFunction, unsigned int>> FindPeer()
{
    std::optional<std::pair<PciFunction, unsigned int>> best;
    std::uint64_t best_size = 0;

    for (const auto &f : AllPciFunctions())
    {
        if (ReadHex(f.sysfs + "/vendor") == kTenstorrentVendor || HeaderType(f.sysfs) != 0
            || !FileExists(f.sysfs + "/driver"))
            continue;

        auto bars = ReadBars(f.sysfs);
        for (unsigned int i = 0; i < bars.size(); i++)
        {
            if (bars[i].memory && bars[i].size >= page_size() && bars[i].size > best_size)
            {
                best = std::make_pair(f, i);
                best_size = bars[i].size;
            }
        }
    }

    return best;
}

void TestUnprivileged(const EnumeratedDevice &dev, const PciFunction &peer, unsigned int bar)
{
    RunUnprivileged([&] {
        DevFd fd(dev.path);
        unsigned int page = page_size();

        Expect(fd.get(), RequestFor(peer.bdf, bar, 0, page), EPERM, "of " + peer.bdf.format() + " unprivileged");
        Expect(fd.get(), RequestFor(peer.bdf, (bar + 1) % kNumStdBars, 0, page), EPERM,
               "of another BAR of " + peer.bdf.format() + " unprivileged");

        // Argument and peer checks come before authorization.
        tenstorrent_map_pci_bar_in in = RequestFor(peer.bdf, bar, 0, page);
        in.flags = 1;
        Expect(fd.get(), in, EINVAL, "with non-zero flags unprivileged");
        Expect(fd.get(), RequestFor(dev.location, 0, 0, page), EINVAL, "of this device unprivileged");
    });
}

void TestPrivileged(const EnumeratedDevice &dev, const PciFunction &peer, unsigned int bar_index)
{
    auto bars = ReadBars(peer.sysfs);
    const Bar &bar = bars[bar_index];
    unsigned int page = page_size();

    {
        DevFd fd(dev.path);

        for (unsigned int i = 0; i < bars.size(); i++)
        {
            if (!bars[i].memory)
            {
                Expect(fd.get(), RequestFor(peer.bdf, i, 0, page), EINVAL,
                       "of non-memory BAR" + std::to_string(i) + " of " + peer.bdf.format());
                break;
            }
        }

        Expect(fd.get(), RequestFor(peer.bdf, bar_index, bar.size, page), EINVAL, "at the end of the BAR");
        Expect(fd.get(), RequestFor(peer.bdf, bar_index, 0, round_up(bar.size + 1, page)), EINVAL,
               "longer than the BAR");

        std::uint64_t dma_address = 0;
        int err = MapPciBar(fd.get(), RequestFor(peer.bdf, bar_index, 0, page), &dma_address);
        if (err == EOPNOTSUPP)
        {
            std::cout << "MAP_PCI_BAR: " << peer.bdf.format()
                      << " is not P2P-reachable on this platform; skipping mapping checks.\n";
            return;
        }
        if (err != 0)
            THROW_TEST_FAILURE("MAP_PCI_BAR of " + peer.bdf.format() + " failed: errno " + std::to_string(err) + ".");
        if (dma_address == 0)
            THROW_TEST_FAILURE("MAP_PCI_BAR returned dma_address 0.");

        Expect(fd.get(), RequestFor(peer.bdf, bar_index, 0, page), EEXIST, "of a page already mapped");

        if (bar.size >= 2 * page)
            Expect(fd.get(), RequestFor(peer.bdf, bar_index, 0, 2 * page), EEXIST, "overlapping a mapped page");

        if (bar.size / page > kMaxMappingsPerFd)
        {
            for (unsigned int i = 1; i < kMaxMappingsPerFd; i++)
                Expect(fd.get(), RequestFor(peer.bdf, bar_index, i * page, page), 0, "of page " + std::to_string(i));

            Expect(fd.get(), RequestFor(peer.bdf, bar_index, kMaxMappingsPerFd * page, page), ENOSPC,
                   "past the per-fd limit");

            // The limit is per fd.
            DevFd fd2(dev.path);
            Expect(fd2.get(), RequestFor(peer.bdf, bar_index, kMaxMappingsPerFd * page, page), 0,
                   "on a second fd");
        }
    }

    // Closing the fd released its mappings.
    DevFd fd(dev.path);
    Expect(fd.get(), RequestFor(peer.bdf, bar_index, 0, page), 0, "after the previous fd closed");
}

}

void TestMapPciBar(const EnumeratedDevice &dev)
{
    {
        DevFd fd(dev.path);
        TestArguments(fd.get(), dev.location);
        TestRefusedPeers(fd.get(), dev);
    }

    auto peer = FindPeer();
    if (!peer)
    {
        std::cout << "MAP_PCI_BAR: no non-Tenstorrent endpoint with a driver and a memory BAR; skipping peer checks.\n";
        return;
    }

    if (AllowlistEmpty())
        TestUnprivileged(dev, peer->first, peer->second);
    else
        std::cout << "MAP_PCI_BAR: p2p_pci_allow is set; skipping unprivileged checks.\n";

    TestPrivileged(dev, peer->first, peer->second);
}
