// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>

#include "enumeration.h"

// Issues RESET_DEVICE with flags.  Returns true if the ioctl succeeded and
// reported success.
bool reset_ioctl(int fd, uint32_t flags);

// The device node of the device at bdf, or "" if there is none yet.
std::string device_path_at(const std::string &bdf);

// Resets the device as tools/reset.c does.  Returns the device's path after
// reset, which differs from the old one if the reset was a hotplug.
std::string ResetDevice(const EnumeratedDevice &dev, int fd);
