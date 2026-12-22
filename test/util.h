// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>
#include <cstring>

struct PciBusDeviceFunction
{
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int function;

    std::string format() const;
};


inline bool operator == (const PciBusDeviceFunction &l, const PciBusDeviceFunction &r)
{
    return l.domain == r.domain && l.bus == r.bus && l.device == r.device && l.function == r.function;
}

inline bool operator != (const PciBusDeviceFunction &l, const PciBusDeviceFunction &r)
{
    return !(l == r);
}

struct Freer
{
    template <class T>
    void operator() (T* p) const { std::free(p); }
};

template <class T>
static inline void zero(T* p)
{
    std::memset(p, 0, sizeof(*p));
}

[[noreturn]] void throw_system_error(const std::string &msg);

std::string read_file(std::string filename);

// Return a list of all names except . and .. in the directory dir_name.
std::vector<std::string> list_dir(const std::string &dir_name);

// Return a list of all files except . and .. in the directory dir_name, with paths including dir_name.
std::vector<std::string> list_dir_full_path(const std::string &dir_name);

// Returns the final component of the path in filename.
std::string basename(const std::string &filename);

// Returns the target for a symlink.
std::string readlink_str(const std::string &link_name);

std::string sysfs_dir_for_bdf(PciBusDeviceFunction bdf);

// IRQs of the device's MSI or MSI-X vectors, ascending, which for
// multi-message MSI is vector order. Empty without MSI or MSI-X.
std::vector<unsigned int> msi_irqs(PciBusDeviceFunction bdf);

// Interrupts taken so far on irq, summed over CPUs, from /proc/interrupts.
unsigned long long interrupt_count(unsigned int irq);

unsigned page_size();

int make_anonymous_temp();

int make_shared_mem();

template <class T, class U>
T round_up(T x, U alignment)
{
    auto remainder = x % alignment;
    return x + ((remainder == 0) ? 0 : alignment) - remainder;
}
