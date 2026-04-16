// SPDX-License-Identifier: GPL-2.0
/*
 * COBRA CXL device driver (gem5 CxlMemory POC)
 *
 * Probes the gem5 CxlMemory PCI device (VendorID=0x8086, DeviceID=0x7890).
 *
 * BAR0 (4 GiB): sector data region.  cobra_cxl_write_sector() writes via
 *               memcpy_toio() directly to BAR0 + sector*512.
 *
 * BAR2 (4 KiB): BWB MMIO status registers (Log_Tail, Log_Head, fill level).
 *               cobra_cxl_bwb_fill_bytes() reads BWB_REG_FILL_BYTES from here
 *               so that the blk-core Policy Engine can use the TRUE hardware
 *               fill level instead of a software approximation.
 *
 * Register offsets within BAR2 (must match BWB_REG_* in cxl_memory.hh):
 *   0x00  LOG_TAIL    uint32  RO
 *   0x04  LOG_HEAD    uint32  RO
 *   0x08  FILL_SLOTS  uint32  RO
 *   0x10  FILL_BYTES  uint64  RO  ← used by blk-core Policy Engine
 *   0x18  CAP_SLOTS   uint32  RO
 *   0x20  CAP_BYTES   uint64  RO
 */

#include <linux/pci.h>
#include <linux/io.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/blkdev.h>
#include "cobra_cxl.h"

#define COBRA_CXL_VENDOR  0x8086
#define COBRA_CXL_DEVICE  0x7890

/* BAR2 register offsets — keep in sync with BWB_REG_* in cxl_memory.hh */
#define COBRA_BWB_REG_LOG_TAIL    0x00U
#define COBRA_BWB_REG_LOG_HEAD    0x04U
#define COBRA_BWB_REG_FILL_SLOTS  0x08U
#define COBRA_BWB_REG_FILL_BYTES  0x10U   /* 64-bit, read with readq() */
#define COBRA_BWB_REG_CAP_SLOTS   0x18U
#define COBRA_BWB_REG_CAP_BYTES   0x20U

static void __iomem *cobra_cxl_bar;       /* BAR0: 4 GiB data region    */
static u64           cobra_cxl_bar_len;
static void __iomem *cobra_cxl_bar2;      /* BAR2: 4 KiB MMIO registers */
static int           cobra_cxl_ok;        /* 1 after successful probe    */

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
		pr_warn_ratelimited("[COBRA-CXL] offset 0x%llx+%u exceeds BAR0 len 0x%llx\n",
				    offset, len, cobra_cxl_bar_len);
		return;
	}
	memcpy_toio(cobra_cxl_bar + offset, data, len);
}
EXPORT_SYMBOL(cobra_cxl_write_sector);

/**
 * cobra_cxl_bwb_fill_bytes - read the true BWB fill level from hardware.
 *
 * Reads the BWB_REG_FILL_BYTES register from BAR2.  The gem5 CxlMemory
 * device maintains Log_Tail and Log_Head atomically and computes:
 *   fill_bytes = (Log_Tail - Log_Head) * 4096
 * clamped to the 256MB BWB capacity.
 *
 * Returns 0 if the device is not ready or BAR2 was not mapped.
 * The caller (blk-core Policy Engine) uses this value to compute the
 * fill percentage and select the correct N_base threshold.
 */
u64 cobra_cxl_bwb_fill_bytes(void)
{
	void __iomem *bar2 = READ_ONCE(cobra_cxl_bar2);

	if (unlikely(!READ_ONCE(cobra_cxl_ok) || !bar2))
		return 0;
	return readq(bar2 + COBRA_BWB_REG_FILL_BYTES);
}
EXPORT_SYMBOL(cobra_cxl_bwb_fill_bytes);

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

	/* ── Map BAR0: 4 GiB data region ───────────────────────────────── */
	cobra_cxl_bar_len = pci_resource_len(pdev, 0);
	cobra_cxl_bar     = pci_iomap(pdev, 0, cobra_cxl_bar_len);
	if (!cobra_cxl_bar) {
		dev_err(&pdev->dev, "pci_iomap BAR0 failed\n");
		pci_disable_device(pdev);
		return -ENOMEM;
	}
	dev_info(&pdev->dev, "[COBRA-CXL] BAR0 mapped: PA=0x%llx len=0x%llx\n",
		 pci_resource_start(pdev, 0), cobra_cxl_bar_len);

	/* ── Map BAR2: 4 KiB BWB status registers (non-fatal if absent) ─── */
	if (pci_resource_len(pdev, 2) > 0) {
		cobra_cxl_bar2 = pci_iomap(pdev, 2, pci_resource_len(pdev, 2));
		if (!cobra_cxl_bar2) {
			dev_warn(&pdev->dev,
				 "[COBRA-CXL] pci_iomap BAR2 failed — "
				 "Policy Engine will use software fill counter\n");
		} else {
			dev_info(&pdev->dev,
				 "[COBRA-CXL] BAR2 mapped: PA=0x%llx len=0x%llx "
				 "(BWB status registers)\n",
				 pci_resource_start(pdev, 2),
				 pci_resource_len(pdev, 2));
		}
	} else {
		dev_info(&pdev->dev,
			 "[COBRA-CXL] BAR2 not present — "
			 "Policy Engine will use software fill counter\n");
	}

	/* Barrier: bar/bar2/len must be visible before setting the ready flag */
	smp_wmb();
	WRITE_ONCE(cobra_cxl_ok, 1);

	return 0;
}

static void cobra_cxl_remove(struct pci_dev *pdev)
{
	WRITE_ONCE(cobra_cxl_ok, 0);
	smp_wmb();
	if (cobra_cxl_bar2) {
		pci_iounmap(pdev, cobra_cxl_bar2);
		cobra_cxl_bar2 = NULL;
	}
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
