// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include "pcie.h"

#include <linux/bitfield.h>
#include <linux/delay.h>

#include "module.h"
#include "device.h"
#include "enumerate.h"
#include "wormhole.h"

#define FW_MSG_PCIE_RETRAIN 0xB6
#define INTERFACE_TIMER_CONTROL_OFF 0x930
#define INTERFACE_TIMER_TARGET_OFF 0x934

#define INTERFACE_TIMER_TARGET 0x1
#define INTERFACE_TIMER_EN 0x1
#define INTERFACE_FORCE_PENDING 0x10

static bool poll_pcie_link_up(struct pci_dev *pdev, u32 timeout_ms) {
	u16 tt_vendor_id;
	ktime_t end_time = ktime_add_ms(ktime_get(), timeout_ms);

	pci_read_config_word(pdev, PCI_VENDOR_ID, &tt_vendor_id);
	while (tt_vendor_id != PCI_VENDOR_ID_TENSTORRENT) {
		if (ktime_after(ktime_get(), end_time)) {
			dev_dbg(&pdev->dev, "device timeout during link up\n");
			return false;
		}

		pci_read_config_word(pdev, PCI_VENDOR_ID, &tt_vendor_id);
		msleep(100);
	}

	dev_dbg(&pdev->dev, "device link up successfully\n");
	return true;
}

bool safe_pci_restore_state(struct pci_dev *pdev) {
	u16 vendor_id;
	bool was_frozen;

	if (!pdev->state_saved)
		return false;

	// Workaround for failed PCI error recovery. Resetting the device drops its
	// link. Where the upstream port reports that as an error (AER or DPC), the
	// PCI core marks the device frozen and, as we have no pci_error_handlers,
	// recovery fails and leaves it so. Since 7.4 (2e2f69fc8ae2) the core does not
	// program MSI on a frozen device, so the restore below would leave the MSI
	// address zero with MSI enabled. Taking part in recovery is the proper fix.
	//
	// Sample this before the test read, so that an error which freezes a working
	// device after this point is left for the core to handle.
	was_frozen = READ_ONCE(pdev->error_state) == pci_channel_io_frozen;

	// Start with a test read. pci_restore_state calls pci_find_next_ext_capability which has
	// a bounded loop that is still long enough to trigger a soft lockup warning if hardware
	// is extremely misbehaving.
	if (pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor_id) != PCIBIOS_SUCCESSFUL
	    || vendor_id != PCI_VENDOR_ID_TENSTORRENT)
		return false;

	// The device has just answered, so if it was frozen before that, it isn't
	// now.  Like pci_dev_set_io_state(), change only frozen, never perm_failure.
	if (was_frozen)
		cmpxchg(&pdev->error_state, pci_channel_io_frozen, pci_channel_io_normal);

	// Still offline means there has been another error. MSI would not be restored,
	// so fail. pci_restore_state consumes the saved state, so check before it, to
	// let the caller try again.
	if (pci_channel_offline(pdev))
		return false;

	pci_restore_state(pdev);
	pci_save_state(pdev);
	return true;
}

bool pcie_hot_reset_and_restore_state(struct pci_dev *pdev) {
	struct pci_dev *bridge_dev = pci_upstream_bridge(pdev);
	u16 bridge_ctrl;
	bool result;
	bool saved_ignore_hotplug = pdev->ignore_hotplug;

	if (!bridge_dev)
		return false;

	pci_ignore_hotplug(pdev);

	// reset link - like pci_reset_secondary_bus, but we don't want the full 1s delay.
	pci_read_config_word(bridge_dev, PCI_BRIDGE_CONTROL, &bridge_ctrl);
	pci_write_config_word(bridge_dev, PCI_BRIDGE_CONTROL, bridge_ctrl | PCI_BRIDGE_CTL_BUS_RESET);

	msleep(2);
	pci_write_config_word(bridge_dev, PCI_BRIDGE_CONTROL, bridge_ctrl);
	msleep(500);

	result = poll_pcie_link_up(pdev, 10000) && safe_pci_restore_state(pdev);

	if (!saved_ignore_hotplug) {
		// There is no pci_unignore_hotplug(), but the flag is just a struct
		// member we can clear directly.
		pdev->ignore_hotplug = 0;
		bridge_dev->ignore_hotplug = 0;
	}

	return result;
}

bool wormhole_complete_pcie_init(struct tenstorrent_device *tt_dev, u8 __iomem* reset_unit_regs) {
	struct pci_dev *pdev = tt_dev->pdev;
	struct pci_dev *bridge_dev = pci_upstream_bridge(pdev);

	unsigned int i;

	if (!bridge_dev || reset_limit == 0)
		return true;

	for (i = 0; i < reset_limit; i++) {
		u16 target_link_speed;
		u16 subsys_vendor_id;
		u16 exit_code;
		bool last_retry = (i == reset_limit - 1);

		pcie_capability_read_word(bridge_dev, PCI_EXP_LNKCTL2, &target_link_speed);
		target_link_speed &= PCI_EXP_LNKCTL2_TLS;

		pci_read_config_word(bridge_dev, PCI_SUBSYSTEM_VENDOR_ID, &subsys_vendor_id);

		if (!wormhole_send_arc_fw_message_with_args(pdev, reset_unit_regs, FW_MSG_PCIE_RETRAIN,
			target_link_speed | (last_retry << 15), subsys_vendor_id, 200000, &exit_code))
			return false;

		if (exit_code == 0) {
			dev_dbg(&pdev->dev, "pcie init passed after %u iterations\n", i);
			return true;
		} else {
			dev_dbg(&pdev->dev, "pcie init failed on iteration %u\n", i);
			if (last_retry)
				return false;
		}

		pci_save_state(pdev);
		if (!pcie_hot_reset_and_restore_state(pdev))
			return false;
	}

	return false;
}

bool pcie_timer_interrupt(struct pci_dev *pdev)
{
	pci_write_config_dword(pdev, INTERFACE_TIMER_TARGET_OFF, INTERFACE_TIMER_TARGET);
	pci_write_config_dword(pdev, INTERFACE_TIMER_CONTROL_OFF, INTERFACE_TIMER_EN | INTERFACE_FORCE_PENDING);
	return true;
}

bool set_reset_marker(struct pci_dev *pdev)
{
	u16 pci_command;

	// pci_command_parity is used as reset marker. Set to 1, check if cleared to 0 after reset
	pci_read_config_word(pdev, PCI_COMMAND, &pci_command);
	pci_write_config_word(pdev, PCI_COMMAND, pci_command | PCI_COMMAND_PARITY);

	return true;
}

bool is_reset_marker_zero(struct pci_dev *pdev)
{
	u16 pci_command;

	// Read the reset marker
	pci_read_config_word(pdev, PCI_COMMAND, &pci_command);
	return (pci_command & PCI_COMMAND_PARITY) == 0;
}
