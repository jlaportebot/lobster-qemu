.. SPDX-License-Identifier: GPL-2.0-or-later

Raspberry Pi 5 (``raspi5b``)
============================

The ``raspi5b`` machine models the Raspberry Pi 5 (BCM2712, four Cortex-A76
cores) closely enough for an unmodified Raspberry Pi OS kernel.  With
``lobster-compat=on`` it instead keeps the older, simplified I/O layout that
LobsterOS uses; everything below about PCIe and RP1 then does not apply.

PCIe
----

Both root complexes that the board's device tree describes are present, as are
the two MSI-X peripherals (MIP) and the reset controller of their bridges.  The
outbound and inbound windows are the ones the guest programs.  PCI domain 2 has
the RP1 I/O chip behind it.  Domain 1 is the external connector: its link is
down unless a device is added, for example::

  -device pci-testdev,bus=pcie.1

RP1
---

A block that is "functional" behaves as its Linux driver expects in use.  A
block that "answers its probe" holds enough registers for the driver to bind,
and does nothing when used.

.. list-table::
   :header-rows: 1
   :widths: 25 20 55

   * - Block
     - State
     - Notes
   * - PCI function, BARs, MSI-X
     - functional
     - edge and level sources, with the per-vector enable and IACK registers
   * - Shared SRAM
     - functional
     -
   * - GPIO, RIO and pads
     - functional
     - interrupts included; only the RIO function drives a pin, and no
       alternate function is connected to a peripheral's pins
   * - UART0 to UART5
     - functional
     - PL011, on the third and later ``-serial`` options
   * - Clocks and PLLs
     - functional
     - registers, clock selection and lock bits; no device changes speed with
       the programmed rates
   * - Mailbox and firmware
     - answers its probe
     - reports a firmware version and no usable features
   * - DMA controller
     - answers its probe
     - no transfers
   * - ADC and temperature sensor
     - answers its probe
     - fixed temperature, zero on the other inputs
   * - PIO
     - not modelled
     - the firmware reports no PIO support, so its driver does not bind
   * - Ethernet (Cadence GEM and BCM54213PE PHY)
     - functional
     - see below
   * - USB
     - functional (qtest verified)
     - two ``usb_dwc3`` xHCI controllers at BAR1+0x200000 (MSI-X 31) and
       BAR1+0x300000 (MSI-X 36), each with 2 USB2 and 1 USB3 root port
       (4x USB2 + 2x USB3 total)
   * - All other peripherals (I2C, SPI, PWM, I2S, camera, display, video)
     - not modelled
     - read as zero; ``-d unimp`` logs the accesses

Ethernet
^^^^^^^^

``eth0`` is a network card like any other: ``-nic user``, ``-nic tap`` and so
on configure it, and its MAC address is put into the device tree as the
firmware does on the board. ``set_link`` on the netdev takes the link away. The
PHY always finds a partner offering 1000 Mbit/s full duplex; speed is not
limited to it.

Transmit and receive checksum offload, jumbo frames and the 1588 timer with
packet timestamps work. Differences from the chip: large send offload is not
offered (``ethtool -k`` shows TSO off), there is no pause or
Energy-Efficient-Ethernet signalling, and the PHY's LEDs and power saving
registers only keep what is written to them.

Real-Time Clock, Power Button, and USB Audio
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

- **RTC (``rpi-rtc``)**: VideoCore mailbox property tags ``0x00030087``
  (``GET_RTC_REG``) and ``0x00038087`` (``SET_RTC_REG``) are implemented in
  ``bcm2835_property.c``, backed by ``QEMU_CLOCK_HOST`` plus a writable offset.
- **Power Button (``pwr_button``)**: QMP ``system_powerdown`` pulses
  ``gpio@7d508500`` line 20 (active low) for 100 ms, raising its edge interrupt
  through ``intc@7d508400`` (``brcm,bcm7271-l2-intc``, GIC SPI 244).
- **USB Audio**: Attach a USB audio device to either RP1 xHCI controller, e.g.::

    -audiodev wav,id=snd0,path=out.wav -device usb-audio,bus=rp1-xhci1.0,audiodev=snd0
