/*
 * Broadcom STB BSC I2C Controller (brcm,brcmstb-i2c)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I2C_BRCMSTB_I2C_H
#define HW_I2C_BRCMSTB_I2C_H

#include "hw/sysbus.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_BRCMSTB_I2C "brcmstb-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(BrcmstbI2CState, BRCMSTB_I2C)

#define BRCMSTB_I2C_SIZE      0x58
#define BRCMSTB_I2C_MAX_BYTES 32

struct BrcmstbI2CState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    I2CBus *bus;
    qemu_irq irq;
    uint32_t chip_enable;
    uint32_t data_in[8];
    uint32_t cnt_reg;
    uint32_t ctl_reg;
    uint32_t iic_enable;
    uint32_t data_out[8];
    uint32_t ctlhi_reg;
    uint32_t scl_param;
};

I2CBus *brcmstb_i2c_get_bus(BrcmstbI2CState *s);

#endif
