/*
 * BCM2712 SD/SDIO host controller (brcm,bcm2712-sdhci)
 *
 * A standard SDHCI "host" block plus the Broadcom "cfg" block around it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_BCM2712_SDHCI_H
#define HW_SD_BCM2712_SDHCI_H

#include "hw/sd/sdhci.h"
#include "qom/object.h"

#define TYPE_BCM2712_SDHCI "bcm2712-sdhci"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712SDHCIState, BCM2712_SDHCI)

/* "host" and "cfg" reg sizes of mmc@fff000 in bcm2712-rpi-5-b.dtb */
#define BCM2712_SDHCI_HOST_SIZE 0x260
#define BCM2712_SDHCI_CFG_SIZE  0x200

struct BCM2712SDHCIState {
    SysBusDevice parent_obj;

    SDHCIState sdhci;
    MemoryRegion host;
    MemoryRegion cfg;

    /* cfg registers sdhci-brcmstb.c writes; held, without further effect */
    uint32_t ctrl;
    uint32_t sd_pin_sel;
    uint32_t cq_capability;
    uint32_t max_50mhz_mode;
};

#endif
