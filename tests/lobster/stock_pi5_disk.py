#!/usr/bin/env python3
"""Boot an untouched Raspberry Pi OS image from its own SD card on raspi5b.

The image is never written: it is copied (to add userconf.txt, the documented
way to create the account) and the guest writes to a qcow2 overlay of the copy.
This script plays the boot firmware: before every start it reads the kernel,
device tree, initramfs and cmdline.txt from the card's boot partition.

Checks: A the root filesystem mounts from cmdline.txt's PARTUUID, B a login
prompt appears on the serial console (and again after "reboot" in the guest),
C the account logs in, the card is mmcblk0, and "poweroff" ends QEMU.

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
LOGIN_RETRY_SECONDS = 15
FAILURE_RE = re.compile(rb"Internal error|Oops|Kernel panic|BUG: |soft lockup"
                        rb"|hung task|Unable to handle kernel|Gave up waiting"
                        rb"|rcu.*(stall|detected)")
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
            "systemctl --failed", "sudo dmesg --level=err,warn")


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


def boot_partition(image):
    """Byte offset and length of the first partition of an MBR image."""
    with open(image, "rb") as disk:
        entry = disk.read(SECTOR)[PARTITION_TABLE:PARTITION_TABLE + 16]
    start = int.from_bytes(entry[8:12], "little")
    sectors = int.from_bytes(entry[12:16], "little")
    return start * SECTOR, sectors * SECTOR


def prepare_card(source, work, password):
    """Copy the image, add the account, and put an overlay on the copy."""
    base = os.path.join(work, "card-base.img")
    if source.endswith(".xz"):
        with lzma.open(source) as packed, open(base, "wb") as out:
            shutil.copyfileobj(packed, out, 1 << 20)
    else:
        run("cp", "--sparse=always", source, base)
    hashed = run("openssl", "passwd", "-6", "-stdin",
                 input=password.encode()).stdout.decode().strip()
    userconf = os.path.join(work, "userconf.txt")
    # A throwaway account on a copy: kept so the card can be looked at later
    with open(os.path.join(work, "password"), "w", encoding="ascii") as out:
        out.write(password + "\n")
    with open(userconf, "w", encoding="ascii") as out:
        out.write(f"{USER}:{hashed}\n")
    offset, _ = boot_partition(base)
    run("mcopy", "-o", "-i", f"{base}@@{offset}", userconf, "::userconf.txt")
    overlay = os.path.join(work, "card.qcow2")
    run("qemu-img", "create", "-q", "-f", "qcow2", "-b", base, "-F", "raw",
        overlay, str(CARD_BYTES))
    return base, overlay


def read_boot_files(base, overlay, work):
    """What the firmware does: fetch the boot files from the card as it is."""
    offset, length = boot_partition(base)
    raw = os.path.join(work, "boot-part.raw")
    mib = 1 << 20
    run("qemu-img", "dd", "-f", "qcow2", "-O", "raw", f"if={overlay}",
        f"of={raw}", "bs=1M", f"count={(offset + length) // mib}")
    for name in BOOT_FILES:
        run("mcopy", "-n", "-o", "-i", f"{raw}@@{offset}", f"::{name}",
            os.path.join(work, name))
    os.remove(raw)


def kernel_cmdline(work):
    """The firmware's command line: the tree's bootargs, then cmdline.txt."""
    dtb = os.path.join(work, "bcm2712-rpi-5-b.dtb")
    tree_args = run("fdtget", "-t", "s", dtb, "/chosen",
                    "bootargs").stdout.decode().strip()
    with open(os.path.join(work, "cmdline.txt"), encoding="ascii") as text:
        args = text.read().strip()
    # /aliases serial0 is the debug UART, which Linux calls ttyAMA10
    args = args.replace("serial0", "ttyAMA10")
    return f"{tree_args} {args} earlycon=pl011,0x107d001000,115200n8"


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
    argv += ["-append", cmdline, "-drive", f"if=sd,format=qcow2,file={overlay}",
             "-display", "none", "-monitor", "none", "-serial", "stdio"]
    return argv + (["-no-reboot"] if reboot_exits else [])


def wants_resize(work):
    with open(os.path.join(work, "cmdline.txt"), encoding="ascii") as text:
        return "resize" in text.read().split()


def start_to_login(options, base, overlay):
    """Start until a login prompt, restarting when the guest asks to."""
    for start in range(1, MAX_STARTS + 1):
        read_boot_files(base, overlay, options.work)
        # A changed cmdline.txt only takes effect if the firmware runs again
        first = wants_resize(options.work)
        cmdline = kernel_cmdline(options.work)
        log = os.path.join(options.work, f"serial-{start}.log")
        began = time.monotonic()
        guest = Guest(qemu_argv(options, overlay, cmdline, first), log)
        try:
            prompt = guest.expect(LOGIN_RE, options.timeout)
        except BaseException:
            guest.close()  # main() never sees this guest
            raise
        if prompt is not None:
            print(f"start {start}: login prompt after "
                  f"{time.monotonic() - began:.0f} s, log {log}", flush=True)
            return guest, cmdline
        code = guest.proc.returncode
        guest.close()
        if code != 0 or not first:
            raise BootError(f"QEMU exited with {code}, see {log}")
        print(f"start {start}: guest rebooted after "
              f"{time.monotonic() - began:.0f} s", flush=True)
    raise BootError(f"no login prompt in {MAX_STARTS} starts")


def try_log_in(guest, password, seconds):
    """Answer the login prompt once; return whether a shell came up."""
    guest.send(USER)
    # The first boot restarts the getty, sometimes after it has read the name:
    # the console then shows a new login prompt instead of asking for a password
    asked = guest.need(rb"Password: |" + LOGIN_RE, seconds)
    if asked.group(0) != b"Password: ":
        return False
    guest.send(password)
    refused = rb"Login incorrect|login: timed out"
    answer = guest.need(refused + rb"|" + PROMPT_RE, seconds)
    return not re.fullmatch(refused, answer.group(0))


def log_in(guest, password, seconds):
    """Log in, waiting out a first boot that has not made the account yet.

    A getty can be up before the service that applies userconf.txt has run, and
    a busy first boot can outlast login's own 60 s limit, so both are retried
    at later prompts until the time allowed has passed.
    """
    deadline = time.monotonic() + seconds
    attempts = 1
    while not try_log_in(guest, password, seconds):
        if time.monotonic() > deadline:
            raise BootError(f"login refused {attempts} times in {seconds} s, "
                            f"see {guest.log_path}")
        print(f"login refused (attempt {attempts}), retrying", flush=True)
        time.sleep(LOGIN_RETRY_SECONDS)
        guest.send("")
        guest.need(LOGIN_RE, seconds)
        attempts += 1
    guest.send("export SYSTEMD_PAGER=cat PAGER=cat; stty cols 200; "
               "bind 'set enable-bracketed-paste off'")
    command(guest, f"echo {password} | sudo -S -p '' true", seconds)


def command(guest, line, seconds):
    """Run one shell command; return its status and output."""
    guest.send(f"{line}; echo \"@@END:$?@@\"")
    guest.need(rb"@@END:\$\?@@\"\r*\n", seconds)
    start = guest.cursor
    match = guest.need(rb"@@END:(\d+)@@", seconds)
    output = guest.data[start:match.start()].decode("utf-8", "replace")
    return int(match.group(1)), output.replace("\r", "")


def check(results, name, passed):
    print(f"{'PASS' if passed else 'FAIL'} {name}", flush=True)
    results.append(passed)


def check_system(guest, cmdline, options, results):
    outputs = {}
    for line in COMMANDS:
        status, output = command(guest, line, options.timeout)
        outputs[line] = output
        print(f"--- $ {line} (status {status})\n{output}", flush=True)
    root = re.search(r"root=(\S+)", cmdline).group(1)
    status, mounted = command(guest, "findmnt -no SOURCE,FSTYPE /",
                              options.timeout)
    partuuid = root.removeprefix("PARTUUID=")
    status, found = command(guest, "lsblk -no PARTUUID /dev/mmcblk0p2",
                            options.timeout)
    check(results, f"A root is /dev/mmcblk0p2 from {root}",
          "/dev/mmcblk0p2 ext4" in mounted and partuuid in found)
    check(results, "C lsblk shows mmcblk0 with p1 and p2",
          all(part in outputs["lsblk"] for part in ("mmcblk0p1", "mmcblk0p2")))
    check(results, "C four processors", bool(
        re.search(r"^CPU\(s\):\s+4$", outputs["lscpu"], re.M)))
    check(results, "C no failed units",
          "0 loaded units listed" in outputs["systemctl --failed"])


def reboot_and_poweroff(guest, password, options, results):
    began = time.monotonic()
    guest.send("sudo reboot")
    guest.need(rb"reboot: Restarting system", options.timeout)
    guest.need(LOGIN_RE, options.timeout)
    print(f"reboot: login prompt again after {time.monotonic() - began:.0f} s")
    check(results, "B reboot in the guest reaches a login prompt", True)
    log_in(guest, password, options.timeout)
    guest.send("sudo poweroff")
    check(results, "C poweroff ends QEMU cleanly",
          guest.wait_exit(options.timeout) == 0)


def parse_args():
    source = os.path.dirname(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))))
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", help="official image, .img or .img.xz")
    parser.add_argument("--work", required=True, help="directory for copies")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--qemu", default=os.path.join(
        source, "build", "qemu-system-aarch64"))
    parser.add_argument("--timeout", type=int, default=900,
                        help="seconds allowed for each boot or command")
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
    base, overlay = prepare_card(options.image, options.work, password)
    results = []
    guest = None
    try:
        guest, cmdline = start_to_login(options, base, overlay)
        check(results, "B login prompt on the serial console", True)
        log_in(guest, password, options.timeout)
        check_system(guest, cmdline, options, results)
        reboot_and_poweroff(guest, password, options, results)
    except (BootError, subprocess.TimeoutExpired) as error:
        print(f"FAIL {error}")
        results.append(False)
    finally:
        if guest:
            guest.close()
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
