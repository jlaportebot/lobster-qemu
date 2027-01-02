"""Ethernet checks for stock_pi5_disk.py: the guest on QEMU's user network.

The other end of every transfer is this process, listening on the loopback
address that the guest reaches as 10.0.2.2.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import base64
import hashlib
import json
import os
import re
import socket
import struct
import threading
import time

MAC = "52:54:00:50:49:05"
NETDEV = "net0"
BLOCK = 1 << 20

# Runs in the guest.  "up": send and report; "down": receive and report.
GUEST_SCRIPT = r'''
import hashlib, os, socket, struct, sys, time
way, port, size, seconds = sys.argv[1], *map(int, sys.argv[2:])
s = socket.create_connection(("10.0.2.2", port), timeout=300)
s.sendall(struct.pack("!4sQI", way.encode().ljust(4), size, seconds))
h, total, start = hashlib.sha256(), 0, time.monotonic()
if way == "up":
    block = os.urandom(1 << 20)
    while total < size or time.monotonic() - start < seconds:
        s.sendall(block)
        h.update(block)
        total += len(block)
    s.shutdown(socket.SHUT_WR)
    theirs = s.makefile("r").readline().split()
else:
    f = s.makefile("rb")
    while True:
        n = struct.unpack("!I", f.read(4))[0]
        if not n:
            break
        data = f.read(n)
        h.update(data)
        total += n
    theirs = f.readline().decode().split()
took = time.monotonic() - start
same = theirs == [str(total), h.hexdigest()]
print("XFER", way, total, round(took, 1), round(total * 8 / took / 1e6, 1),
      "same" if same else "DIFFERENT")
'''


def qemu_args(work):
    """A user network with a chosen MAC address, and QMP to pull the cable."""
    return ["-nic", f"user,id={NETDEV},mac={MAC}",
            "-qmp", f"unix:{os.path.join(work, 'qmp.sock')},server=on,"
            "wait=off"]


def receive(conn, reply):
    digest, total = hashlib.sha256(), 0
    while data := conn.recv(BLOCK):
        digest.update(data)
        total += len(data)
    reply.sendall(f"{total} {digest.hexdigest()}\n".encode())


def send(conn, size, seconds):
    digest, total, start = hashlib.sha256(), 0, time.monotonic()
    block = os.urandom(BLOCK)
    while total < size or time.monotonic() - start < seconds:
        conn.sendall(struct.pack("!I", len(block)) + block)
        digest.update(block)
        total += len(block)
    conn.sendall(struct.pack("!I", 0))
    conn.sendall(f"{total} {digest.hexdigest()}\n".encode())


def serve(listener):
    while True:
        try:
            conn, _ = listener.accept()
        except OSError:
            return  # the listener was closed
        with conn:
            head = conn.recv(16, socket.MSG_WAITALL)
            way, size, seconds = struct.unpack("!4sQI", head)
            if way.strip() == b"up":
                receive(conn, conn)
            else:
                send(conn, size, seconds)


def set_link(work, up):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.connect(os.path.join(work, "qmp.sock"))
        lines = sock.makefile("r")
        lines.readline()
        for request in ({"execute": "qmp_capabilities"},
                        {"execute": "set_link",
                         "arguments": {"name": NETDEV, "up": up}}):
            sock.sendall(json.dumps(request).encode() + b"\n")
            while "return" not in (answer := json.loads(lines.readline())):
                if "error" in answer:
                    raise RuntimeError(answer)


# name, command, what its output must match
LINK_CHECKS = (
    ("eth0 is macb on a BCM54213PE",
     "sudo dmesg | grep -E 'macb|eth0'",
     r"(?s)Cadence GEM rev 0x00070109.*PHY \[\S+:01\] driver "
     r"\[Broadcom BCM54213PE\].*Link is Up - 1Gbps/Full"),
    ("eth0 has the MAC address of the VM",
     "cat /sys/class/net/eth0/address", MAC),
    ("eth0 is up at 1000/full",
     "cat /sys/class/net/eth0/{operstate,speed,duplex} | xargs",
     r"up 1000 full"),
    ("DHCP gave the user network's address",
     "nm-online -q -t 90; ip -4 -o addr show eth0", r"inet 10\.0\.2\.15/24"),
    ("DNS answers", "getent ahostsv4 deb.debian.org", r"\d+\.\d+\.\d+\.\d+"),
    ("apt-get update exits 0",
     "sudo apt-get update -q; echo status=$?", r"status=0\s*$"),
)
LINK_STATE = "sleep 5; cat /sys/class/net/eth0/operstate"


def check_links(run, check, results):
    for name, line, pattern in LINK_CHECKS:
        output = run(line)
        check(results, name, bool(re.search(pattern, output)))


def check_cable(work, run, check, results):
    for up, state in ((False, "down"), (True, "up")):
        set_link(work, up)
        check(results, f"set_link {state} reaches eth0",
              run(LINK_STATE).split()[-1:] == [state])
    run("nm-online -q -t 90")


def check_transfers(run, check, results, size, seconds):
    listener = socket.create_server(("127.0.0.1", 0))
    threading.Thread(target=serve, args=(listener,), daemon=True).start()
    port = listener.getsockname()[1]
    run("command -v iperf3 || echo the image has no iperf3")
    script = base64.b64encode(GUEST_SCRIPT.encode()).decode()
    run(f"echo {script} | base64 -d > netxfer.py")
    for way in ("up", "down"):
        output = run(f"python3 netxfer.py {way} {port} {size} {seconds}")
        check(results, f"{way}load of {size >> 20} MiB or more for {seconds} s "
              "arrives intact", bool(re.search(r"XFER .* same\s*$", output)))
    listener.close()
    output = run("dmesg | grep -iE 'transmit queue|NETDEV WATCHDOG|"
                 "tx.timeout|link is down' || true; ip -s link show eth0")
    # "Link is Down" is expected from the explicit set_link test above;
    # Bluetooth hci0 timeouts are unrelated (no Bluetooth chip modelled);
    # ignore the echoed shell command line itself.
    bad = [line for line in output.splitlines()
           if "Bluetooth:" not in line
           and "grep -iE" not in line
           and re.search(r"transmit queue|NETDEV WATCHDOG|tx.timeout",
                         line, re.I)]
    check(results, "no transmit timeout", not bad)


def check_network(work, run, check, results, size, seconds):
    check_links(run, check, results)
    check_cable(work, run, check, results)
    check_transfers(run, check, results, size, seconds)
