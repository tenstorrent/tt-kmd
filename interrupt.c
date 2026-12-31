// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#include "interrupt.h"

#include <linux/pci.h>
#include <linux/types.h>
#include <linux/interrupt.h>

#include "device.h"
#include "enumerate.h"

static irqreturn_t irq_handler(int irq, void *device)
{
	struct tenstorrent_device *tt_dev = device;

	if (tt_dev->dev_class->interrupt)
		tt_dev->dev_class->interrupt(tt_dev);

	return IRQ_HANDLED;
}

bool tenstorrent_enable_interrupts(struct tenstorrent_device *tt_dev)
{
	if (pci_alloc_irq_vectors(tt_dev->pdev, 1, 1, PCI_IRQ_ALL_TYPES) <= 0)
		goto out_pci_alloc_irq_vectors_failed;

	if (request_irq(pci_irq_vector(tt_dev->pdev, 0), irq_handler,
			IRQF_SHARED, TENSTORRENT, tt_dev) != 0)
		goto out_request_irq_failed;

	tt_dev->interrupt_enabled = true;
	return true;

out_request_irq_failed:
	pci_free_irq_vectors(tt_dev->pdev);
out_pci_alloc_irq_vectors_failed:
	return false;
}

void tenstorrent_disable_interrupts(struct tenstorrent_device *tt_dev)
{
	if (tt_dev->interrupt_enabled) {
		struct pci_dev *pdev = tt_dev->pdev;

		/*
		 * free_irq() deactivates the MSI vector and zeroes its address
		 * while MSI Enable is still set until pci_free_irq_vectors().
		 * Clear MSI Enable first so Blackhole software-generated MSIs
		 * do not target bus address 0 during that window.
		 */
		if (pdev->msi_enabled && pdev->msi_cap) {
			u16 ctrl;

			pci_read_config_word(pdev, pdev->msi_cap + PCI_MSI_FLAGS, &ctrl);
			ctrl &= ~PCI_MSI_FLAGS_ENABLE;
			pci_write_config_word(pdev, pdev->msi_cap + PCI_MSI_FLAGS, ctrl);
		}

		free_irq(pci_irq_vector(pdev, 0), tt_dev);
		pci_free_irq_vectors(pdev);
		tt_dev->interrupt_enabled = false;
	}
}
