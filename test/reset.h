// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

#include "enumeration.h"

// Resets the device as tools/reset.c does.  Returns the device's path after
// reset, which differs from the old one if the reset was a hotplug.
std::string ResetDevice(const EnumeratedDevice &dev, int fd);
