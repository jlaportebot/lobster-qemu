"""What a Raspberry Pi OS boot on raspi5b may and may not print.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import re

ANSI_RE = re.compile(r"\x1b\[[0-9;:?]*[A-Za-z]")

# A line that matches any of these fails the run, unless it is in KNOWN
BAD_RE = re.compile("|".join((
    r"Internal error: ", r"\bOops\b", r"Kernel panic - ", r"\bBUG: ",
    r"Unable to handle kernel ", r"WARNING: CPU: \d+", r"Call trace:",
    r"INFO: task .+ blocked for more than ", r"Gave up waiting for ",
    r"rcu: INFO: rcu_\w+ (self-)?detected (expedited )?stalls? ",
    r"I/O error, dev ", r"Buffer I/O error on ", r"EXT4-fs error ",
    r"EXT4-fs \(\S+\): (error|warning)", r"Remounting filesystem read-only",
    r"mmc(0|blk0): (error |ADMA error|Timeout|Unexpected|Card stuck|recovery "
    r"failed|Got \w+ interrupt|tried to HW reset|Card removed)",
    r"mmcblk0: recovery failed", r"SDHCI REGISTER DUMP",
    r"You are in emergency mode", r"systemd\[1\]: Freezing execution",
    r"Failed to start ", r"Dependency failed for ",
    r"Failed to fork off sandboxing environment",
)))

# (pattern, why it is expected on this machine)
KNOWN = (
    (r"KASLR disabled due to lack of seed", "no firmware to add kaslr-seed"),
    (r"OF: reserved mem: invalid reg property size in 'linux,cma'",
     "a tree fix-up of the firmware, not applied"),
    (r"brcm-pcie \S+: PCIe RC controller misconfigured as Endpoint",
     "PCIe is not modelled yet (stage S3)"),
    (r"brcm-pcie \S+: probe with driver brcm-pcie failed with error -22",
     "PCIe is not modelled yet (stage S3)"),
    (r"platform (rp1_firmware|cam0_reg|cam1_reg|leds): deferred probe pending",
     "RP1 sits behind PCIe (stage S3)"),
    (r"hrtimer: interrupt took \d+ ns", "the host was busy"),
    (r"of_clk_hw_onecell_get: invalid index (7|11)$",
     "firmware clocks of the ISP and HEVC blocks are not provided"),
    (r"(pispbe|rpi-hevc-dec) \S+: (error -ENOENT: Failed to (get clock|probe "
     r"hardware)|probe with driver \S+ failed with error -2)$",
     "no ISP and no HEVC decoder"),
    (r"hci_uart_bcm serial0-0: supply v(bat|ddio) not found, using dummy",
     "no supply for it in the official tree"),
    (r"Bluetooth: hci0: (command 0x[0-9a-f]+ tx timeout|BCM: (failed to write "
     r"update baudrate|Reset failed) \(-110\)|Failed to set baudrate)",
     "no Bluetooth chip on the UART"),
)
KNOWN_RE = re.compile("|".join(pattern for pattern, _ in KNOWN))

# dmesg's own lines; the journal writes "name[pid]:" lines on the same console
DMESG_RE = re.compile(r"^\[\s*\d+\.\d+\] (?![\w().-]+\[\d+\]: )(.*)$")


def clean(text):
    return ANSI_RE.sub("", text).replace("\r", "")


def bad_lines(path):
    """Lines of a complete serial log that fail the run."""
    with open(path, "rb") as log:
        text = clean(log.read().decode("utf-8", "replace"))
    return [line for line in text.split("\n")
            if BAD_RE.search(line) and not KNOWN_RE.search(line)]


def unknown_dmesg(output):
    """Errors and warnings of dmesg that nobody has explained."""
    matches = (DMESG_RE.match(line) for line in clean(output).split("\n"))
    return [match[0] for match in matches
            if match and not KNOWN_RE.search(match[1])]
