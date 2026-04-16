/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __COBRA_CXL_H
#define __COBRA_CXL_H

#include <linux/types.h>
#include <linux/blkdev.h>

#ifdef CONFIG_COBRA_CXL
int  cobra_cxl_ready(void);
void cobra_cxl_write_sector(sector_t sector, const void *data, unsigned int len);
/**
 * cobra_cxl_bwb_fill_bytes - read the true BWB fill level from hardware.
 *
 * Returns the number of bytes currently occupied in the 256MB Byte-Write
 * Buffer, as reported by the CxlMemory device's BAR2 MMIO register
 * (BWB_REG_FILL_BYTES = (Log_Tail - Log_Head) * 4096).
 *
 * Returns 0 if the device is not ready or BAR2 was not mapped.
 * The blk-core Policy Engine uses this value instead of a software counter
 * to compute the N_base threshold and GC watermarks.
 */
u64  cobra_cxl_bwb_fill_bytes(void);
#else
static inline int  cobra_cxl_ready(void) { return 0; }
static inline void cobra_cxl_write_sector(sector_t s, const void *d, unsigned int l) {}
static inline u64  cobra_cxl_bwb_fill_bytes(void) { return 0; }
#endif

#endif /* __COBRA_CXL_H */
