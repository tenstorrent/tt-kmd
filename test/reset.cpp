// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Helpers for the tests that reset the device (ttkmd_test --reset).

#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>

#include "ioctl.h"

#include "enumeration.h"
#include "reset.h"
#include "test_failure.h"

bool reset_ioctl(int fd, uint32_t flags)
{
    tenstorrent_reset_device r{};
    r.in.output_size_bytes = sizeof(r.out);
    r.in.flags = flags;

    return ioctl(fd, TENSTORRENT_IOCTL_RESET_DEVICE, &r) == 0 && r.out.result == 0;
}

// The device node of the device at bdf, or "" if there is none yet.  Found
// through sysfs as tools/reset.c does, since hotplug may renumber it.
std::string device_path_at(const std::string &bdf)
{
    std::string path;
    DIR *dir = opendir(("/sys/bus/pci/devices/" + bdf + "/tenstorrent").c_str());
    if (!dir)
        return path;

    while (dirent *entry = readdir(dir)) {
        int id;
        if (sscanf(entry->d_name, "tenstorrent!%d", &id) == 1) {
            path = "/dev/tenstorrent/" + std::to_string(id);
            break;
        }
    }

    closedir(dir);
    return path;
}

// Resets the device as tools/reset.c does.  Returns the device's path after
// reset, which differs from the old one if the reset was a hotplug.
std::string ResetDevice(const EnumeratedDevice &dev, int fd)
{
    std::string bdf = dev.location.format();

    if (!reset_ioctl(fd, TENSTORRENT_RESET_DEVICE_ASIC_RESET))
        THROW_TEST_FAILURE("ASIC reset failed");

    // Done once firmware clears the reset marker, bit 6 of the PCI command
    // register.
    std::string config = "/sys/bus/pci/devices/" + bdf + "/config";
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        int cfd = open(config.c_str(), O_RDONLY);
        unsigned char cmd = 0;
        bool done = false;

        if (cfd >= 0) {
            done = pread(cfd, &cmd, 1, 4) == 1 && !(cmd & (1 << 6));
            close(cfd);
        }
        if (done)
            break;
        if (std::chrono::steady_clock::now() > deadline)
            THROW_TEST_FAILURE("Timed out waiting for reset");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    for (;;) {
        std::string path = device_path_at(bdf);
        int nfd = path.empty() ? -1 : open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (nfd >= 0) {
            bool ok = reset_ioctl(nfd, TENSTORRENT_RESET_DEVICE_POST_RESET);
            close(nfd);
            if (!ok)
                THROW_TEST_FAILURE("POST_RESET failed");
            return path;
        }
        if (std::chrono::steady_clock::now() > deadline)
            THROW_TEST_FAILURE("Device did not come back after reset");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
