#!/usr/bin/env python3
"""Boot an untouched Raspberry Pi OS image from its own SD card on raspi5b.

The image is never written.  It is decompressed once into --cache and reused as
a read-only base; userconf.txt (the documented way to create the account) and
everything the guest writes go to a per-run qcow2 overlay.
This script plays the boot firmware: before every start it reads the kernel,
device tree, initramfs and cmdline.txt from the card's boot partition.  The
first boot gives the disk a new identifier and rewrites cmdline.txt, so its
reboot has to come back to the firmware.

Checks: A the root filesystem mounts from the image's own cmdline.txt PARTUUID
(and later from the rewritten one), B a login prompt appears on the serial
console (again after the first boot's "reboot", and after one inside QEMU),
once the journal, forwarded to that console, says the boot has finished,
C the account logs in, the card is mmcblk0, and "poweroff" ends QEMU.  At the
The network checks (stock_pi5_net.py) need the host to reach the package
mirrors.  At the
end every serial log and every dmesg must be free of errors that
stock_pi5_log.py does not explain.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import argparse
import grp
import lzma
import os
import re
import secrets
import selectors
import shutil
import signal
import subprocess
import sys
import time

from stock_pi5_log import bad_lines, clean, unknown_dmesg
import stock_pi5_net

USER = "pitest"
SECTOR = 512
PARTITION_TABLE = 446
CARD_BYTES = 8 << 30  # QEMU wants a power of two; also leaves room to grow
BOOT_FILES = ("kernel_2712.img", "bcm2712-rpi-5-b.dtb", "initramfs_2712",
              "cmdline.txt")
MAX_STARTS = 3
KILL_SECONDS = 60
# Backstop should this script itself be killed: QEMU never runs longer
QEMU_LIMIT_SECONDS = 7200
CHUNK = 64 << 10  # one qcow2 cluster
# The throwaway card: nothing on it has to survive a crash of the host
CARD_CACHE = "cache=unsafe,detect-zeroes=unmap,discard=unmap"
# A login prompt shows long before the first boot has made the account.  With
# the journal forwarded to the console, the guest says itself when it is ready;
# the last console= makes the serial port /dev/console
CONSOLE_ARGS = ("console=ttyAMA10,115200 "
                "systemd.journald.forward_to_console=1")
BOOTED_RE = rb"Startup finished in [^\n]*\(userspace\)"
# The kernel's own wording of each report, so that no other line can match
FAILURE_RE = re.compile(
    rb"Internal error: |Oops|Kernel panic - |BUG: |Unable to handle kernel "
    rb"|INFO: task .+ blocked for more than |Gave up waiting for "
    rb"|rcu: INFO: rcu_\w+ (self-)?detected (expedited )?stalls? "
    rb"|You are in emergency mode|systemd\[1\]: Freezing execution")
# A report is printed line by line: read on before giving up on the guest
FAILURE_DRAIN_SECONDS = 30
LOGIN_RE = rb"\S+ login: "
# "$ " of the shell prompt, possibly with a colour reset between the two
PROMPT_RE = rb"\$(?:\x1b\[[0-9;]*m)* "
# systemd kills all its generators after 90 s and then freezes: keep the margin
# in view
GENERATOR_TIMES = ("systemctl show -p GeneratorsStartTimestampMonotonic"
                   " -p GeneratorsFinishTimestampMonotonic")
# The first of these waits for the boot to finish, so the timings are complete
COMMANDS = ("systemctl is-system-running --wait", "systemd-analyze",
            "systemd-analyze blame | head -n 15", GENERATOR_TIMES,
            "uname -a", "lscpu", "free -h", "lsblk", "cat /proc/cmdline",
            "systemctl --failed")
# RP1 behind PCIe: the functions of the real board, interrupts through MSI-X
# and MIP, and a GPIO edge made by switching the pull of an input
RP1_CHECKS = (
    # the whole listing, as the board prints it
    ("C lspci -nn lists what the board lists", "lspci -nn",
     r"\A\s*0002:00:00\.0 PCI bridge \[0604\]: Broadcom Inc\."
     r" and subsidiaries"
     r" BCM2712 PCIe Bridge \[14e4:2712\] \(rev 30\)\s*\n"
     r"0002:01:00\.0 Ethernet controller \[0200\]: Raspberry Pi Ltd"
     r" RP1 PCIe 2\.0 South Bridge \[1de4:0001\]\s*\Z"),
    ("C no /dev/pio0: PIO is not modelled", "ls /dev/pio0 2>&1",
     r"No such file"),
    ("C the firmware mailbox of RP1 took interrupts",
     "grep rp1_irq_chip /proc/interrupts",
     r"(?m)^\s*\d+:(\s+\d+){0,3}\s+[1-9]\d*\b.*rp1_irq_chip\s+58 Level"),
    ("C pinctrl drives a GPIO high", "pinctrl set 4 op dh; pinctrl get 4",
     r"4: op .*\| hi"),
    ("C gpioset drives a GPIO low",
     "gpioset -t0 -c gpiochip0 4=0; pinctrl get 4", r"4: op .*\| lo"),
    ("C gpiomon sees an edge through the RP1 interrupt",
     "pinctrl set 5 ip pd; (sleep 2; pinctrl set 5 pu) & "
     "timeout 20 gpiomon -n 1 -e rising -c gpiochip0 5; wait",
     r"(?m)rising\s.*\b5\b"),
    # for comparison with the board's /proc/interrupts and lspci -xxxx
    ("C interrupts go through rp1_irq_chip", "cat /proc/interrupts",
     r"rp1_irq_chip\s+58 Level"),
    ("C configuration space can be read", "sudo lspci -D -xxxx",
     r"(?s)0002:01:00\.0 .*\n100: 01 00 02 00 "),
)


class BootError(Exception):
    """A check could not be passed."""


class Guest:
    """One QEMU process with its serial console on stdin and stdout."""

    def __init__(self, argv, log_path):
        self.log_path = log_path
        self.data = bytearray()
        self.cursor = 0
        self.log = open(log_path, "wb")
        with open(log_path + ".stderr", "wb") as errors:
            # Its own process group, so that close() reaches QEMU through any
            # wrapper (under KVM the direct child is sudo, which we may not
            # signal)
            self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                         stdout=subprocess.PIPE, stderr=errors,
                                         start_new_session=True)
        self.selector = selectors.DefaultSelector()
        self.selector.register(self.proc.stdout, selectors.EVENT_READ)

    def _read(self, wait):
        if not self.selector.select(wait):
            return True
        chunk = os.read(self.proc.stdout.fileno(), 65536)
        self.data += chunk
        self.log.write(chunk)
        self.log.flush()
        return bool(chunk)

    def drain(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline and self._read(1.0):
            pass

    def expect(self, pattern, seconds):
        """Wait for pattern; return its match, or None if QEMU exited."""
        deadline = time.monotonic() + seconds
        regex = re.compile(pattern)
        while True:
            match = regex.search(self.data, self.cursor)
            if match:
                self.cursor = match.end()
                return match
            if FAILURE_RE.search(self.data):
                self.drain(FAILURE_DRAIN_SECONDS)
                raise BootError(f"kernel failure, see {self.log_path}")
            if time.monotonic() > deadline:
                raise BootError(f"no {pattern!r} after {seconds} s, "
                                f"see {self.log_path}")
            if not self._read(1.0):
                self.proc.wait()
                return None

    def need(self, pattern, seconds):
        match = self.expect(pattern, seconds)
        if match is None:
            raise BootError(f"QEMU exited ({self.proc.returncode}) before "
                            f"{pattern!r}, see {self.log_path}")
        return match

    def send(self, line):
        self.proc.stdin.write(line.encode() + b"\r")
        self.proc.stdin.flush()

    def wait_exit(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline and self._read(1.0):
            pass
        return self.proc.wait(timeout=max(1.0, deadline - time.monotonic()))

    def close(self):
        if self.proc.poll() is None:
            os.killpg(self.proc.pid, signal.SIGKILL)
            self.proc.wait(timeout=KILL_SECONDS)
        self.log.close()


def run(*argv, **kwargs):
    return subprocess.run(argv, check=True, capture_output=True, **kwargs)


def image_partuuid(image):
    """PARTUUID of the second partition: the MBR's disk identifier and 02."""
    with open(image, "rb") as disk:
        disk.seek(PARTITION_TABLE - 6)
        identifier = int.from_bytes(disk.read(4), "little")
    return f"{identifier:08x}-02"


def boot_partition(image):
    """Byte offset and length of the first partition of an MBR image."""
    with open(image, "rb") as disk:
        entry = disk.read(SECTOR)[PARTITION_TABLE:PARTITION_TABLE + 16]
    start = int.from_bytes(entry[8:12], "little")
    sectors = int.from_bytes(entry[12:16], "little")
    return start * SECTOR, sectors * SECTOR


def base_image(source, cache):
    """The raw image to back the card with, decompressed once if need be."""
    if not source.endswith(".xz"):
        return os.path.abspath(source)
    name = os.path.basename(source).removesuffix(".xz")
    base = os.path.join(os.path.abspath(cache), name)
    if not os.path.exists(base):
        partial = base + ".partial"
        with lzma.open(source) as packed, open(partial, "wb") as out:
            shutil.copyfileobj(packed, out, 1 << 20)
        os.chmod(partial, 0o444)
        os.rename(partial, base)
    return base


def window(overlay, offset, length):
    """qemu-img options for a byte range of the card."""
    return (f"driver=raw,offset={offset},size={length},file.driver=qcow2,"
            f"file.file.driver=file,file.file.filename={overlay}")


def dump_boot_partition(base, overlay, work):
    """Copy the card's boot partition into a sparse raw file."""
    offset, length = boot_partition(base)
    raw = os.path.join(work, "boot-part.raw")
    run("qemu-img", "convert", "-O", "raw", "--image-opts",
        window(overlay, offset, length), raw)
    return raw, offset


def write_changes(before, after, overlay, offset):
    """Write the clusters of after that differ from before to the card."""
    chunk = after + ".chunk"
    with open(before, "rb") as old, open(after, "rb") as new:
        position = 0
        while data := new.read(CHUNK):
            if data != old.read(CHUNK):
                with open(chunk, "wb") as out:
                    out.write(data)
                run("qemu-img", "convert", "-n", "-f", "raw",
                    "--target-image-opts", chunk,
                    window(overlay, offset + position, len(data)))
            position += len(data)
    os.remove(chunk)


def add_account(base, overlay, work, password):
    """Put userconf.txt on the overlay's boot partition."""
    hashed = run("openssl", "passwd", "-6", "-stdin",
                 input=password.encode()).stdout.decode().strip()
    userconf = os.path.join(work, "userconf.txt")
    # A throwaway account on a copy: kept so the card can be looked at later
    with open(os.path.join(work, "password"), "w", encoding="ascii") as out:
        out.write(password + "\n")
    with open(userconf, "w", encoding="ascii") as out:
        out.write(f"{USER}:{hashed}\n")
    raw, offset = dump_boot_partition(base, overlay, work)
    changed = raw + ".new"
    run("cp", "--sparse=always", raw, changed)
    run("mcopy", "-o", "-i", changed, userconf, "::userconf.txt")
    write_changes(raw, changed, overlay, offset)
    os.remove(raw)
    os.remove(changed)


def prepare_card(base, work, password):
    """A fresh card: an overlay on the base, with the account file on it."""
    overlay = os.path.join(work, "card.qcow2")
    run("qemu-img", "create", "-q", "-f", "qcow2", "-b", base, "-F", "raw",
        overlay, str(CARD_BYTES))
    add_account(base, overlay, work, password)
    return overlay


def read_boot_files(base, overlay, work):
    """What the firmware does: fetch the boot files from the card as it is."""
    raw, _ = dump_boot_partition(base, overlay, work)
    for name in BOOT_FILES:
        run("mcopy", "-n", "-o", "-i", raw, f"::{name}",
            os.path.join(work, name))
    os.remove(raw)


def kernel_cmdline(work, guest_timeout):
    """The firmware's command line: the tree's bootargs, then cmdline.txt."""
    dtb = os.path.join(work, "bcm2712-rpi-5-b.dtb")
    tree_args = run("fdtget", "-t", "s", dtb, "/chosen",
                    "bootargs").stdout.decode().strip()
    with open(os.path.join(work, "cmdline.txt"), encoding="ascii") as text:
        args = text.read().strip()
    # /aliases serial0 is the debug UART, which Linux calls ttyAMA10
    args = args.replace("serial0", "ttyAMA10")
    extra = ""
    if guest_timeout:
        extra = (f" systemd.default_device_timeout_sec={guest_timeout}"
                 f" systemd.default_timeout_start_sec={guest_timeout}")
    return (f"{tree_args} {args} earlycon=pl011,0x107d001000,115200n8 "
            f"{CONSOLE_ARGS}{extra}")


def kvm_wrapper():
    """Run QEMU with the kvm group for that process only, if it is needed.

    /dev/kvm can belong to whoever holds the desktop seat.  setpriv adds the
    group to this one process and changes nothing on the host.
    """
    if os.access("/dev/kvm", os.R_OK | os.W_OK):
        return []
    groups = [str(g) for g in os.getgroups()]
    groups.append(str(grp.getgrnam("kvm").gr_gid))
    return ["sudo", "-n", "setpriv", f"--reuid={os.getuid()}",
            f"--regid={os.getgid()}", "--groups=" + ",".join(groups),
            "--reset-env", "--"]


def qemu_argv(options, overlay, cmdline, reboot_exits):
    argv = kvm_wrapper() if options.accel == "kvm" else []
    # --foreground keeps QEMU in this process group, where close() signals it
    argv += ["timeout", "--foreground", "--signal=KILL",
             str(QEMU_LIMIT_SECONDS), options.qemu, "-M", "raspi5b", "-m", "4G"]
    if options.accel == "kvm":
        argv += ["-accel", "kvm", "-cpu", "host"]
    else:
        argv += ["-accel", "tcg,thread=multi"]
    for flag, name in (("-kernel", "kernel_2712.img"),
                       ("-dtb", "bcm2712-rpi-5-b.dtb"),
                       ("-initrd", "initramfs_2712")):
        argv += [flag, os.path.join(options.work, name)]
    drive = f"if=sd,format=qcow2,file={overlay},{CARD_CACHE}"
    argv += ["-append", cmdline, "-drive", drive,
             "-display", "none", "-monitor", "none", "-serial", "stdio"]
    argv += stock_pi5_net.qemu_args(options.work)
    return argv + (["-no-reboot"] if reboot_exits else [])


def wants_resize(work):
    with open(os.path.join(work, "cmdline.txt"), encoding="ascii") as text:
        return "resize" in text.read().split()


def wait_for_login(guest, seconds):
    """Wait until the boot has finished; return False if QEMU exited."""
    if guest.expect(BOOTED_RE, seconds) is None:
        return False
    # Ask for a fresh prompt: the earlier ones predate the end of the boot
    guest.send("")
    guest.need(LOGIN_RE, seconds)
    return True


def start_to_login(options, base, overlay, number=1):
    """Start until a login prompt, restarting when the guest asks to."""
    for start in range(number, number + MAX_STARTS):
        read_boot_files(base, overlay, options.work)
        # A changed cmdline.txt only takes effect if the firmware runs again
        first = wants_resize(options.work)
        cmdline = kernel_cmdline(options.work, options.guest_timeout)
        log = os.path.join(options.work, f"serial-{start}.log")
        options.logs.append(log)
        began = time.monotonic()
        guest = Guest(qemu_argv(options, overlay, cmdline, first), log)
        guest.reboot_exits, guest.number = first, start
        try:
            booted = wait_for_login(guest, options.timeout)
        except BaseException:
            guest.close()  # main() never sees this guest
            raise
        if booted:
            print(f"start {start}: booted, login prompt after "
                  f"{time.monotonic() - began:.0f} s, log {log}", flush=True)
            return guest, cmdline
        code = guest.proc.returncode
        guest.close()
        if code != 0 or not first:
            raise BootError(f"QEMU exited with {code}, see {log}")
        print(f"start {start}: guest rebooted after "
              f"{time.monotonic() - began:.0f} s", flush=True)
    raise BootError(f"no login prompt in {MAX_STARTS} starts")


def log_in(guest, password, seconds):
    """Answer the login prompt and prepare the shell for scripting."""
    guest.send(USER)
    guest.need(rb"Password: ", seconds)
    guest.send(password)
    refused = rb"Login incorrect|login: timed out"
    answer = guest.need(refused + rb"|" + PROMPT_RE, seconds)
    if re.fullmatch(refused, answer.group(0)):
        raise BootError(f"login refused, see {guest.log_path}")
    guest.send("export SYSTEMD_PAGER=cat PAGER=cat; stty cols 200; "
               "bind 'set enable-bracketed-paste off'")
    command(guest, f"echo {password} | sudo -S -p '' true", seconds)
    command(guest, f"echo {password} | sudo -S -p '' sh -c "
            f"'echo \"{USER} ALL=(ALL) NOPASSWD: ALL\" > "
            f"/etc/sudoers.d/{USER} && chmod 440 /etc/sudoers.d/{USER}'",
            seconds)


def command(guest, line, seconds):
    """Run one shell command; return its status and output."""
    guest.send(f"{line}; echo \"@@END:$?@@\"")
    guest.need(rb"@@END:\$\?@@\"\r*\n", seconds)
    start = guest.cursor
    match = guest.need(rb"@@END:(\d+)@@", seconds)
    output = guest.data[start:match.start()].decode("utf-8", "replace")
    return int(match.group(1)), output.replace("\r", "")


def without_journal(output):
    """The journal, forwarded to the console, can cut into any output."""
    return re.sub(r"(?m)\[ *\d+\.\d+\] \S+\[\d+\]: .*\n", "", clean(output))


def check(results, name, passed):
    print(f"{'PASS' if passed else 'FAIL'} {name}", flush=True)
    results.append(passed)


def check_root(guest, cmdline, options, results, partuuid=None):
    """A: / is the card's second partition, named as cmdline.txt names it."""
    root = re.search(r"root=PARTUUID=(\S+)", cmdline).group(1)
    _, mounted = command(guest, "findmnt -no SOURCE,FSTYPE /", options.timeout)
    if partuuid:  # the image's own: the first boot replaces it on the card
        matches = root == partuuid
    else:
        _, found = command(guest, "lsblk -no PARTUUID /dev/mmcblk0p2",
                           options.timeout)
        matches = root in found
    check(results, f"A root is /dev/mmcblk0p2 from PARTUUID={root}",
          matches and "/dev/mmcblk0p2 ext4" in mounted)


def check_clean(results, name, lines):
    for line in lines[:20]:
        print(f"  unexpected: {line}")
    check(results, name, not lines)


def check_dmesg(guest, options, results):
    status, output = command(guest, "sudo dmesg --level=err,warn",
                             options.timeout)
    print(f"--- $ sudo dmesg --level=err,warn (status {status})\n{output}",
          flush=True)
    check_clean(results, "C dmesg has no unexplained error or warning",
                unknown_dmesg(output) if status == 0 else ["dmesg failed"])


def check_system(guest, options, results):
    outputs = {}
    for line in COMMANDS:
        status, output = command(guest, line, options.timeout)
        outputs[line] = output
        print(f"--- $ {line} (status {status})\n{output}", flush=True)
    check(results, "C lsblk shows mmcblk0 with p1 and p2",
          all(part in outputs["lsblk"] for part in ("mmcblk0p1", "mmcblk0p2")))
    check(results, "C four processors", bool(
        re.search(r"^CPU\(s\):\s+4$", outputs["lscpu"], re.M)))
    check(results, "C no failed units",
          "0 loaded units listed" in outputs["systemctl --failed"])
    check_rp1(guest, options, results)
    check_network(guest, options, results)
    check_dmesg(guest, options, results)


def check_rp1(guest, options, results):
    for name, line, pattern in RP1_CHECKS:
        status, output = command(guest, line, options.timeout)
        print(f"--- $ {line} (status {status})\n{output}", flush=True)
        check(results, name,
              bool(re.search(pattern, without_journal(output))))


def check_network(guest, options, results):
    def run(line):
        status, output = command(guest, line, options.timeout)
        print(f"--- $ {line[:100]} (status {status})\n{output}", flush=True)
        return without_journal(output)

    # emulation is slow: less data, a shorter run
    size, seconds = (1 << 30, 60) if options.accel == "kvm" else (64 << 20, 20)
    stock_pi5_net.check_network(options.work, run, check, results, size,
                                seconds)


def restart_through_firmware(guest, options, base, overlay):
    """The reboot that ends the first boot: QEMU exits and is started anew."""
    began = time.monotonic()
    guest.send("sudo reboot")
    code = guest.wait_exit(options.timeout)
    guest.close()
    if code != 0:
        raise BootError(f"QEMU exited with {code}, see {guest.log_path}")
    started = start_to_login(options, base, overlay, guest.number + 1)
    print(f"first-boot reboot: booted again after "
          f"{time.monotonic() - began:.0f} s", flush=True)
    return started


def reboot_and_poweroff(guest, password, options, results):
    began = time.monotonic()
    guest.send("sudo reboot")
    guest.need(rb"reboot: Restarting system", options.timeout)
    if not wait_for_login(guest, options.timeout):
        raise BootError(f"QEMU exited on reboot, see {guest.log_path}")
    print(f"reboot inside QEMU: login prompt after "
          f"{time.monotonic() - began:.0f} s")
    check(results, "B reboot in the guest reaches a login prompt", True)
    log_in(guest, password, options.timeout)
    check_dmesg(guest, options, results)
    guest.send("sudo poweroff")
    check(results, "C poweroff ends QEMU cleanly",
          guest.wait_exit(options.timeout) == 0)


def parse_args():
    source = os.path.dirname(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))))
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", help="official image, .img or .img.xz")
    parser.add_argument("--work", required=True, help="directory for one run")
    parser.add_argument("--cache", help="directory that keeps the decompressed "
                        "image between runs (default: parent of --work)")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--qemu", default=os.path.join(
        source, "build", "qemu-system-aarch64"))
    parser.add_argument("--timeout", type=int, default=900,
                        help="seconds allowed for each boot or command")
    # Emulating every instruction, a first boot on a busy host can outlast
    # systemd's 90 s for a device and end in emergency mode: udevd is not up
    # while rpi-resize's daemon-reload runs
    parser.add_argument("--guest-timeout", type=int,
                        help="raise systemd's device and start timeouts to "
                        "this many seconds (default: the image's own)")
    return parser.parse_args()


def stop(signum, _frame):
    """Turn a termination signal into an exit that runs the cleanup."""
    sys.exit(128 + signum)


def main():
    options = parse_args()
    for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(signum, stop)
    os.environ["MTOOLS_SKIP_CHECK"] = "1"
    os.makedirs(options.work, exist_ok=True)
    password = secrets.token_hex(8)
    began = time.monotonic()
    options.logs = []
    cache = options.cache or os.path.dirname(os.path.abspath(options.work))
    base = base_image(options.image, cache)
    overlay = prepare_card(base, options.work, password)
    results = []
    guest = None
    try:
        guest, cmdline = start_to_login(options, base, overlay)
        check(results, "B login prompt on the serial console", True)
        log_in(guest, password, options.timeout)
        print(f"working shell {time.monotonic() - began:.0f} s after the start "
              "of the script", flush=True)
        check_root(guest, cmdline, options, results, image_partuuid(base))
        if guest.reboot_exits:
            guest, cmdline = restart_through_firmware(guest, options, base,
                                                      overlay)
            log_in(guest, password, options.timeout)
        check_root(guest, cmdline, options, results)
        check_system(guest, options, results)
        reboot_and_poweroff(guest, password, options, results)
    except (BootError, subprocess.TimeoutExpired) as error:
        print(f"FAIL {error}")
        results.append(False)
    finally:
        if guest:
            guest.close()
    # After the last guest is gone, so that the logs are complete
    for log in options.logs:
        check_clean(results, f"no unexplained error in {os.path.basename(log)}",
                    bad_lines(log))
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
