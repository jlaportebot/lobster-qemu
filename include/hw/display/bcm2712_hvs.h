/*
 * BCM2712 HVS (Hardware Video Scaler) generation 6
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_BCM2712_HVS_H
#define HW_DISPLAY_BCM2712_HVS_H

#include "hw/sysbus.h"
#include "ui/console.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "qom/object.h"

#define TYPE_BCM2712_HVS "bcm2712-hvs"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712HVSState, BCM2712_HVS)

#define BCM2712_HVS_SIZE        0x1a000
#define BCM2712_HVS_DLIST_OFF   0x4000
#define BCM2712_HVS_DLIST_WORDS 4096
#define BCM2712_HVS_NUM_CH      3
#define BCM2712_HVS_MAX_PLANES  32

/* Display list pixel formats (vc4 SCALER6_CTL0_FORMAT_*) */
#define HVS_FMT_RGB565      4
#define HVS_FMT_RGBA8888    7
#define HVS_FMT_BGRA8888    8
#define HVS_FMT_ABGR8888    9
#define HVS_FMT_ARGB8888    10
#define HVS_FMT_XRGB8888    11
#define HVS_FMT_YUV420      16
#define HVS_FMT_NV12        17
#define HVS_FMT_XRGB2101010 24

/* Plane descriptor (simplified gen-6 decoded view) */
typedef struct BCM2712HVSPlane {
    uint32_t fmt;
    uint32_t dst_x, dst_y, dst_w, dst_h;
    uint32_t src_w, src_h;
    uint32_t pitch;
    uint32_t uv_pitch;
    uint64_t addr;
    uint64_t uv_addr;
    uint8_t alpha;
    uint8_t order_rgba;
    uint8_t alpha_mode;
    bool hflip;
    bool vflip;
} BCM2712HVSPlane;

struct BCM2712HVSState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    QemuConsole *con;
    qemu_irq eof_irq[BCM2712_HVS_NUM_CH];
    uint32_t dispctrl;
    uint32_t disp_ctrl0[BCM2712_HVS_NUM_CH];
    uint32_t dispstat;
    uint32_t disp_list_x[BCM2712_HVS_NUM_CH];
    uint32_t disp_bkgnd[BCM2712_HVS_NUM_CH];
    uint32_t dlist[BCM2712_HVS_DLIST_WORDS];
    uint32_t width;
    uint32_t height;
    bool dirty;
};

#endif
