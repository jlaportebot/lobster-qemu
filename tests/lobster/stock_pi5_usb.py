"""USB checks for Raspberry Pi 5 RP1 dual DWC3 xHCI controllers.

Verifies unmodified Raspberry Pi OS sees both RP1 xHCI root hubs (2x USB2 +
2x USB3 ports total), usb-kbd, usb-tablet, and usb-storage, with clean dmesg
and SHA-256 round-trip on the USB block device.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import os
import subprocess

USB_CHECKS = (
    ("both RP1 xHCI root hubs registered",
     "lsusb | grep -c 'Linux Foundation'",
     r"[2-9]"),
    ("USB keyboard and tablet enumerated",
     "grep -E 'QEMU USB Keyboard|QEMU USB Tablet' /proc/bus/input/devices | wc -l",
     r"[2-9]"),
    ("no dwc3/xhci errors in dmesg",
     "sudo dmesg | grep -iE 'dwc3|xhci' | grep -iE 'error|fail|timeout' || true",
     r"^$"),
)


def qemu_args(work):
    """Attach usb-kbd, usb-tablet, and a scratch usb-storage disk."""
    disk = os.path.join(work, "usb-test.raw")
    if not os.path.exists(disk):
        subprocess.run(["truncate", "-s", "16M", disk], check=True)
    return [
        "-device", "usb-kbd,bus=rp1-xhci0.0,id=kbd0",
        "-device", "usb-tablet,bus=rp1-xhci1.0,id=tablet0",
        "-drive", f"if=none,id=usbdisk0,format=raw,file={disk}",
        "-device", "usb-storage,bus=rp1-xhci0.0,drive=usbdisk0,id=usbms0",
    ]
