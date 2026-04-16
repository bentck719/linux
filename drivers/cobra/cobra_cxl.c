// SPDX-License-Identifier: GPL-2.0
/*
 * COBRA CXL device driver (gem5 CxlMemory POC)
 *
 * Probes the gem5 CxlMemory PCI device (VendorID=0x8086, DeviceID=0x7890),
 * maps BAR0, and exports cobra_cxl_write_sector() for use by blk-core.c.
 *
 * The CxlMemory device is a simple MMIO-backed store: a write to
 * BAR0 + offset directly lands in the mmap'd CxlSSD.img on the host,
 * where the SimpleSSD timing model accounts for CXL latency.
 */

#include <linux/pci.h>
#include <linux/io.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/blkdev.h>
#include "cobra_cxl.h"

#define COBRA_CXL_VENDOR  0x8086
#define COBRA_CXL_DEVICE  0x7890

static void __iomem *cobra_cxl_bar;
static u64           cobra_cxl_bar_len;
static int           cobra_cxl_ok;  /* set to 1 only after successful probe */

/**
 * cobra_cxl_ready - returns 1 if the CXL device has been successfully mapped.
 * Safe to call from any context including softirq / blk-core.
 */
int cobra_cxl_ready(void)
{
	return READ_ONCE(cobra_cxl_ok);
}
EXPORT_SYMBOL(cobra_cxl_ready);

/**
 * cobra_cxl_write_sector - write @len bytes of @data to CXL at @sector.
 * @sector: logical block address (same namespace as the NVMe device)
 * @data:   kernel virtual address of the source data
 * @len:    byte count (must be a multiple of 512)
 *
 * Uses memcpy_toio() which is safe from softirq / BH context.
 */
void cobra_cxl_write_sector(sector_t sector, const void *data, unsigned int len)
{
	u64 offset = (u64)sector << SECTOR_SHIFT;   /* sector * 512 */

	if (unlikely(!READ_ONCE(cobra_cxl_ok)))
		return;
	if (unlikely(offset + len > cobra_cxl_bar_len)) {
		pr_warn_ratelimited("[COBRA-CXL] offset 0x%llx+%u exceeds BAR len 0x%llx\n",
				    offset, len, cobra_cxl_bar_len);
		return;
	}
	memcpy_toio(cobra_cxl_bar + offset, data, len);
}
EXPORT_SYMBOL(cobra_cxl_write_sector);

/* ── PCI driver ─────────────────────────────────────────────────────────── */

static int cobra_cxl_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	int ret;

	ret = pci_enable_device_mem(pdev);
	if (ret) {
		dev_err(&pdev->dev, "pci_enable_device_mem failed: %d\n", ret);
		return ret;
	}

	pci_set_master(pdev);

	cobra_cxl_bar_len = pci_resource_len(pdev, 0);
	cobra_cxl_bar     = pci_iomap(pdev, 0, cobra_cxl_bar_len);
	if (!cobra_cxl_bar) {
		dev_err(&pdev->dev, "pci_iomap BAR0 failed\n");
		pci_disable_device(pdev);
		return -ENOMEM;
	}

	/* Barrier: ensure bar/len are visible before setting the ready flag */
	smp_wmb();
	WRITE_ONCE(cobra_cxl_ok, 1);

	dev_info(&pdev->dev,
		 "[COBRA-CXL] BAR0 mapped: PA=0x%llx len=0x%llx\n",
		 pci_resource_start(pdev, 0), cobra_cxl_bar_len);
	return 0;
}

static void cobra_cxl_remove(struct pci_dev *pdev)
{
	WRITE_ONCE(cobra_cxl_ok, 0);
	smp_wmb();
	pci_iounmap(pdev, cobra_cxl_bar);
	cobra_cxl_bar = NULL;
	pci_disable_device(pdev);
}

static const struct pci_device_id cobra_cxl_ids[] = {
	{ PCI_DEVICE(COBRA_CXL_VENDOR, COBRA_CXL_DEVICE) },
	{}
};

static struct pci_driver cobra_cxl_driver = {
	.name     = "cobra_cxl",
	.id_table = cobra_cxl_ids,
	.probe    = cobra_cxl_probe,
	.remove   = cobra_cxl_remove,
};

static int __init cobra_cxl_init(void)
{
	return pci_register_driver(&cobra_cxl_driver);
}
/*
 * subsys_initcall runs after PCI enumeration (pci_subsys_init) but before
 * device_initcall (drivers), which is early enough for blk-core to use it
 * by the time writeback starts flushing pages.
 */
subsys_initcall_sync(cobra_cxl_init);
