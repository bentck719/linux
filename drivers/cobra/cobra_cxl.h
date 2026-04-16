/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __COBRA_CXL_H
#define __COBRA_CXL_H

#include <linux/types.h>
#include <linux/blkdev.h>

#ifdef CONFIG_COBRA_CXL
int  cobra_cxl_ready(void);
void cobra_cxl_write_sector(sector_t sector, const void *data, unsigned int len);
#else
static inline int  cobra_cxl_ready(void) { return 0; }
static inline void cobra_cxl_write_sector(sector_t s, const void *d, unsigned int l) {}
#endif

#endif /* __COBRA_CXL_H */
