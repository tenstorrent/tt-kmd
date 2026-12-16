// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#include <iostream>
#include <string>

#include "util.h"
#include "enumeration.h"
#include "test_failure.h"

void TestGetDriverInfo(const EnumeratedDevice &dev);
void TestGetDeviceInfo(const EnumeratedDevice &dev);
void TestConfigSpace(const EnumeratedDevice &dev, bool check_aer);
void TestQueryMappings(const EnumeratedDevice &dev);
void TestDmaBuf(const EnumeratedDevice &dev);
void TestNocDmaBuf(const EnumeratedDevice &dev);
void TestPinPages(const EnumeratedDevice &dev);
void TestLock(const EnumeratedDevice &dev);
void TestHwmon(const EnumeratedDevice &dev);
void TestIoctlOverrun(const EnumeratedDevice &dev);
void TestIoctlZeroing(const EnumeratedDevice &dev);
void TestMapPeerBar(const EnumeratedDevice &dev1, const EnumeratedDevice &dev2);
void TestImportDmabuf(const EnumeratedDevice &initiator, const EnumeratedDevice &target);
void TestTlbs(const EnumeratedDevice &dev);
void TestTlbExport(const EnumeratedDevice &dev);
void TestDeviceRelease(const EnumeratedDevice &dev);
void TestMappingsDebugfs(const EnumeratedDevice &dev);
void TestProcfsPids(const EnumeratedDevice &dev);
void TestExcl(const EnumeratedDevice &dev);
void TestSmcMsg(const EnumeratedDevice &dev);
void TestNocIo(const EnumeratedDevice &dev);
void TestEvents(const EnumeratedDevice &dev);
void TestEventsReset(const EnumeratedDevice &dev);
void TestImportDmabufReset(const EnumeratedDevice &initiator, const EnumeratedDevice &target);

int main(int argc, char *argv[])
{
    bool at_least_one_device = false;

    // When running inside a VM aer seems to be disabled, --skip-aer skips that
    // check so the rest of the tests will run.
    bool check_aer = true;

    // --reset allows tests that reset the device.  They are opt-in, so that a
    // run never takes the device through a reset unless asked to.
    bool allow_reset = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--skip-aer") {
            check_aer = false;
        } else if (arg == "--reset") {
            allow_reset = true;
        } else {
            std::cerr << "Usage: " << argv[0] << " [--skip-aer] [--reset]\n";
            return 2;
        }
    }

    auto devs = EnumerateDevices();
    for (const auto &d : devs)
    {
        std::cout << "Testing " << d.path << " @ " << d.location.format() << '\n';

        TestGetDriverInfo(d);
        TestGetDeviceInfo(d);
        TestConfigSpace(d, check_aer);
        TestQueryMappings(d);
        TestDmaBuf(d);
        TestNocDmaBuf(d);
        TestPinPages(d);
        TestLock(d);
        TestHwmon(d);
        TestIoctlOverrun(d);
        TestIoctlZeroing(d);
        TestTlbs(d);
        TestTlbExport(d);
        TestNocIo(d);
        TestMappingsDebugfs(d);
        TestProcfsPids(d);
        TestExcl(d);
        TestSmcMsg(d);
        TestEvents(d);
        TestDeviceRelease(d);

        at_least_one_device = true;
    }

    for (unsigned int i = 0; i < devs.size(); i++)
    {
        for (unsigned int j = 0; j < devs.size(); j++)
        {
            TestMapPeerBar(devs[i], devs[j]);
        }
    }

    // Each device imports a window of the next one.
    for (unsigned int i = 0; i < devs.size(); i++)
        TestImportDmabuf(devs[i], devs[(i + 1) % devs.size()]);

    if (!at_least_one_device)
        THROW_TEST_FAILURE("No devices found.");

    // Last, because a reset can bring a device back under another number,
    // leaving the paths in devs stale.
    if (allow_reset) {
        if (devs.size() > 1)
            TestImportDmabufReset(devs[0], devs[1]);
        for (const auto &d : EnumerateDevices())
            TestEventsReset(d);
    } else {
        std::cout << "Skipping reset tests: run with --reset to allow a device reset\n";
    }

    return 0;
}
