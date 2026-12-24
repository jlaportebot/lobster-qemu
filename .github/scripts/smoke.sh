#!/usr/bin/env bash
# Smoke test for a QEMU binary directory: machine list, qemu-img, real boot.
# usage: smoke.sh <bindir> <workdir>
set -uo pipefail

BINDIR=$(cd "$1" && pwd)
WORKDIR=$2
BOOT_TIMEOUT=${BOOT_TIMEOUT:-240}
# Longest a command that only prints or creates something may run.
CMD_TIMEOUT=${CMD_TIMEOUT:-60}
MONITOR_PORT=${MONITOR_PORT:-45454}
EXE=""
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) EXE=".exe" ;; esac
QEMU="$BINDIR/qemu-system-aarch64$EXE"
QIMG="$BINDIR/qemu-img$EXE"
KERNEL_URL=${KERNEL_URL:-https://github.com/jlaportebot/lobster-os/releases/download/kernel-nightly/kernel8.img}
DTB_URL=${DTB_URL:-https://raw.githubusercontent.com/jlaportebot/pi5-emulator/master/bcm2712-rpi-5-b.dtb}

# Thread and module state of a stuck QEMU, taken before it is killed.
# SMOKE_GDB may name a gdb for backtraces.
dump_process() { # <pid>
    local pid=$1
    if [ -n "$EXE" ]; then
        pid=$(cat "/proc/$1/winpid" 2>/dev/null)
        echo "--- windows process $pid"
        timeout 60 "$(cygpath -S)/WindowsPowerShell/v1.0/powershell.exe" -NoProfile -Command "\$p = Get-Process -Id $pid;
            'window title: ' + \$p.MainWindowTitle; 'cpu seconds: ' + \$p.CPU;
            \$p.Threads | ForEach-Object { 'thread {0} {1} {2}' -f \$_.Id, \$_.ThreadState, \$_.WaitReason };
            \$p.Modules | ForEach-Object { \$_.FileName }"
    else
        ps -o pid,stat,wchan,time,args -p "$pid"
    fi
    local gdb=${SMOKE_GDB:-$(command -v gdb)}
    if [ -n "$gdb" ]; then
        echo "--- backtraces"
        timeout 120 "$gdb" -batch -p "$pid" -ex "info sharedlibrary" \
            -ex "thread apply all bt" 2>&1 | tail -150
    fi
}

kill_hard() { # <pid>
    kill -9 "$1" 2>/dev/null
    [ -n "$EXE" ] && taskkill //F //IM "qemu-system-aarch64.exe" >/dev/null 2>&1
    wait "$1" 2>/dev/null
}

# A start that hangs before it prints anything is often the Windows loader:
# start it again under gdb, which reports the loader's status, and list the
# imports.  SMOKE_GDB's directory also holds ntldd.
dump_start() { # <command...>
    [ -n "$EXE" ] && [ -n "${SMOKE_GDB:-}" ] || return 0
    echo "--- the same command under gdb"
    timeout 60 "$SMOKE_GDB" -batch -ex run -ex "info sharedlibrary" \
        -ex "thread apply all bt" --args "$@" 2>&1 | tail -80
    kill_hard 0
    echo "--- imports not found, or found outside the package and Windows"
    timeout 60 "$(dirname "$SMOKE_GDB")/ntldd.exe" -R "$1" 2>&1 |
        grep -viE 'windows.system32|api-ms-|ext-ms-' | sort -u | head -60
    echo "--- package"
    ls "$BINDIR"
}

# Run a command that must finish by itself; 124 and a dump if it does not.
limited() { # <command...>
    "$@" > cmd.stdout 2> cmd.stderr &
    local pid=$! i
    for ((i = 0; i < CMD_TIMEOUT; i++)); do
        kill -0 "$pid" 2>/dev/null || break
        sleep 1
    done
    if kill -0 "$pid" 2>/dev/null; then
        echo "FAIL: still running after ${CMD_TIMEOUT}s: $*"
        dump_process "$pid"
        kill_hard "$pid"
        dump_start "$@"
        cat cmd.stdout cmd.stderr
        return 124
    fi
    wait "$pid"
    local status=$?
    cat cmd.stdout
    cat cmd.stderr >&2
    if [ $status -ne 0 ]; then
        echo "exit status $status: $*" >&2
        dump_start "$@" >&2
    fi
    return $status
}

# What the guest and the emulator were doing when the boot did not finish.
dump_boot() {
    echo "--- monitor"
    if exec 3<>"/dev/tcp/127.0.0.1/$MONITOR_PORT"; then
        printf 'info status\ninfo registers\ninfo cpus\n' >&3
        timeout 10 cat <&3 | tail -60
        exec 3>&-
    fi
    dump_process "$QPID"
}

mkdir -p "$WORKDIR"
cd "$WORKDIR" || exit 1

echo "== machines"
limited "$QEMU" --version || { echo "FAIL: --version"; exit 1; }
limited "$QEMU" -M help > machines.txt || {
    echo "FAIL: -M help"; cat machines.txt; exit 1; }
machines=$(cat machines.txt)
for m in raspi5b raspi5b-2g raspi5b-8g raspi5b-16g; do
    if ! echo "$machines" | grep -qE "^$m( |$)"; then
        echo "FAIL: machine $m missing"; echo "$machines"; exit 1
    fi
    echo "ok $m"
done

echo "== qemu-img"
limited "$QIMG" --version || { echo "FAIL: qemu-img"; exit 1; }
limited "$QIMG" create -f qcow2 t.qcow2 64M >/dev/null || {
    echo "FAIL: qemu-img create"; exit 1; }

echo "== boot"
[ -s kernel8.img ] || curl -fsSL --retry 5 -o kernel8.img "$KERNEL_URL" || exit 1
[ -s bcm2712-rpi-5-b.dtb ] || curl -fsSL --retry 5 -o bcm2712-rpi-5-b.dtb "$DTB_URL" || exit 1
rm -f serial.log
"$QEMU" -M raspi5b,graphics=on -m 4G -kernel kernel8.img \
    -dtb bcm2712-rpi-5-b.dtb -display none -serial file:serial.log \
    -monitor "tcp:127.0.0.1:$MONITOR_PORT,server=on,wait=off" \
    > qemu.stdout 2> qemu.stderr &
QPID=$!
rc=1
for ((i = 0; i < BOOT_TIMEOUT; i++)); do
    if grep -q "desktop-ready" serial.log 2>/dev/null; then rc=0; break; fi
    if ! kill -0 "$QPID" 2>/dev/null; then echo "qemu exited early"; break; fi
    sleep 1
done
[ $rc -ne 0 ] && kill -0 "$QPID" 2>/dev/null && dump_boot
kill_hard "$QPID"
if [ $rc -eq 0 ]; then
    echo "PASS: desktop-ready after ~${i}s"
else
    echo "FAIL: no desktop-ready within ${BOOT_TIMEOUT}s"
    tail -20 serial.log qemu.stderr 2>/dev/null
fi
exit $rc
