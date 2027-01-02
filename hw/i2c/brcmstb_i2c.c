/*
 * Broadcom STB BSC I2C Controller (brcm,brcmstb-i2c)
 *
 * Matches Linux drivers/i2c/busses/i2c-brcmstb.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "hw/i2c/brcmstb_i2c.h"
#include "migration/vmstate.h"

#define REG_CHIP_ENABLE  0x00
#define REG_DATA_IN0     0x04
#define REG_DATA_IN7     0x20
#define REG_CNT_REG      0x24
#define REG_CTL_REG      0x28
#define REG_IIC_ENABLE   0x2c
#define REG_DATA_OUT0    0x30
#define REG_DATA_OUT7    0x4c
#define REG_CTLHI_REG    0x50
#define REG_SCL_PARAM    0x54

#define IIC_ENABLE_EN    (1u << 0)
#define IIC_ENABLE_NOACK (1u << 1)
#define IIC_ENABLE_RESTART (1u << 6)
#define IIC_ENABLE_INT   (1u << 4)

#define CTL_REG_DT_MASK  0x03u
#define CTL_DT_WRITE     0x00u
#define CTL_DT_READ      0x01u
#define CTL_DT_WR_RD     0x02u

#define CTLHI_DATA_DIS   (1u << 0)
#define CTLHI_NO_STOP    (1u << 1)

static void brcmstb_i2c_do_write(BrcmstbI2CState *s, uint8_t addr,
                                 unsigned count)
{
    unsigned i;

    if (i2c_start_send(s->bus, addr)) {
        s->iic_enable |= IIC_ENABLE_NOACK;
        return;
    }
    for (i = 0; i < count; i++) {
        uint8_t byte = (s->data_in[i / 4] >> ((i % 4) * 8)) & 0xffu;
        if (i2c_send(s->bus, byte)) {
            s->iic_enable |= IIC_ENABLE_NOACK;
            break;
        }
    }
    if (!(s->ctlhi_reg & CTLHI_NO_STOP)) {
        i2c_end_transfer(s->bus);
    }
}

static void brcmstb_i2c_do_read(BrcmstbI2CState *s, uint8_t addr,
                                unsigned count)
{
    unsigned i;

    if (i2c_start_recv(s->bus, addr)) {
        s->iic_enable |= IIC_ENABLE_NOACK;
        return;
    }
    memset(s->data_out, 0, sizeof(s->data_out));
    for (i = 0; i < count; i++) {
        uint8_t byte = i2c_recv(s->bus);
        s->data_out[i / 4] |= (uint32_t)byte << ((i % 4) * 8);
    }
    if (!(s->ctlhi_reg & CTLHI_NO_STOP)) {
        i2c_end_transfer(s->bus);
    }
}

static void brcmstb_i2c_transfer(BrcmstbI2CState *s)
{
    uint8_t addr = s->chip_enable & 0x7fu;
    unsigned count = s->cnt_reg & 0x3fu;
    unsigned dt = s->ctl_reg & CTL_REG_DT_MASK;

    if (count > BRCMSTB_I2C_MAX_BYTES) {
        count = BRCMSTB_I2C_MAX_BYTES;
    }
    s->iic_enable &= ~IIC_ENABLE_NOACK;

    if (dt == CTL_DT_WRITE) {
        brcmstb_i2c_do_write(s, addr, count);
    } else if (dt == CTL_DT_READ) {
        brcmstb_i2c_do_read(s, addr, count);
    } else if (dt == CTL_DT_WR_RD) {
        unsigned wcount = count > 0 ? 1 : 0;
        brcmstb_i2c_do_write(s, addr, wcount);
        if (!(s->iic_enable & IIC_ENABLE_NOACK)) {
            brcmstb_i2c_do_read(s, addr, count);
        }
    }

    s->iic_enable &= ~IIC_ENABLE_EN;
    s->iic_enable |= IIC_ENABLE_INT;
    qemu_irq_raise(s->irq);
}

static uint64_t brcmstb_i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    BrcmstbI2CState *s = opaque;

    if (offset >= REG_DATA_IN0 && offset <= REG_DATA_IN7) {
        return s->data_in[(offset - REG_DATA_IN0) / 4];
    }
    if (offset >= REG_DATA_OUT0 && offset <= REG_DATA_OUT7) {
        return s->data_out[(offset - REG_DATA_OUT0) / 4];
    }
    switch (offset) {
    case REG_CHIP_ENABLE:
        return s->chip_enable;
    case REG_CNT_REG:
        return s->cnt_reg;
    case REG_CTL_REG:
        return s->ctl_reg;
    case REG_IIC_ENABLE:
        return s->iic_enable;
    case REG_CTLHI_REG:
        return s->ctlhi_reg;
    case REG_SCL_PARAM:
        return s->scl_param;
    default:
        return 0;
    }
}

static void brcmstb_i2c_write(void *opaque, hwaddr offset, uint64_t val,
                              unsigned size)
{
    BrcmstbI2CState *s = opaque;
    uint32_t v = val;

    if (offset >= REG_DATA_IN0 && offset <= REG_DATA_IN7) {
        s->data_in[(offset - REG_DATA_IN0) / 4] = v;
        return;
    }
    switch (offset) {
    case REG_CHIP_ENABLE:
        s->chip_enable = v;
        break;
    case REG_CNT_REG:
        s->cnt_reg = v;
        break;
    case REG_CTL_REG:
        s->ctl_reg = v;
        break;
    case REG_IIC_ENABLE:
        s->iic_enable = v;
        if (!(v & IIC_ENABLE_INT)) {
            qemu_irq_lower(s->irq);
        }
        if (v & IIC_ENABLE_EN) {
            brcmstb_i2c_transfer(s);
        }
        break;
    case REG_CTLHI_REG:
        s->ctlhi_reg = v;
        break;
    case REG_SCL_PARAM:
        s->scl_param = v;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "brcmstb-i2c: bad write offset 0x%" HWADDR_PRIx "\n",
                      offset);
        break;
    }
}

static const MemoryRegionOps brcmstb_i2c_ops = {
    .read = brcmstb_i2c_read,
    .write = brcmstb_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

I2CBus *brcmstb_i2c_get_bus(BrcmstbI2CState *s)
{
    return s->bus;
}

static void brcmstb_i2c_reset(DeviceState *dev)
{
    BrcmstbI2CState *s = BRCMSTB_I2C(dev);

    s->chip_enable = 0;
    memset(s->data_in, 0, sizeof(s->data_in));
    s->cnt_reg = 0;
    s->ctl_reg = 0;
    s->iic_enable = 0;
    memset(s->data_out, 0, sizeof(s->data_out));
    s->ctlhi_reg = 0;
    s->scl_param = 0;
    qemu_irq_lower(s->irq);
}

static void brcmstb_i2c_realize(DeviceState *dev, Error **errp)
{
    BrcmstbI2CState *s = BRCMSTB_I2C(dev);

    s->bus = i2c_init_bus(dev, "i2c");
    memory_region_init_io(&s->iomem, OBJECT(s), &brcmstb_i2c_ops, s,
                          TYPE_BRCMSTB_I2C, BRCMSTB_I2C_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

static const VMStateDescription vmstate_brcmstb_i2c = {
    .name = TYPE_BRCMSTB_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(chip_enable, BrcmstbI2CState),
        VMSTATE_UINT32_ARRAY(data_in, BrcmstbI2CState, 8),
        VMSTATE_UINT32(cnt_reg, BrcmstbI2CState),
        VMSTATE_UINT32(ctl_reg, BrcmstbI2CState),
        VMSTATE_UINT32(iic_enable, BrcmstbI2CState),
        VMSTATE_UINT32_ARRAY(data_out, BrcmstbI2CState, 8),
        VMSTATE_UINT32(ctlhi_reg, BrcmstbI2CState),
        VMSTATE_UINT32(scl_param, BrcmstbI2CState),
        VMSTATE_END_OF_LIST()
    }
};

static void brcmstb_i2c_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = brcmstb_i2c_realize;
    dc->vmsd = &vmstate_brcmstb_i2c;
    device_class_set_legacy_reset(dc, brcmstb_i2c_reset);
}

static const TypeInfo brcmstb_i2c_info = {
    .name          = TYPE_BRCMSTB_I2C,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BrcmstbI2CState),
    .class_init    = brcmstb_i2c_class_init,
};

static void brcmstb_i2c_register_types(void)
{
    type_register_static(&brcmstb_i2c_info);
}

type_init(brcmstb_i2c_register_types)
