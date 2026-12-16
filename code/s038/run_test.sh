#!/usr/bin/env bash
# Launch QEMU with an NVMe device and feed a command script to the firmware's
# UART CLI, capturing the serial console in build/run.log.
# Usage: ./run_test.sh [command file] [run seconds]
# Set LBA4K=1 to expose 4 KiB logical/physical block size on the device.
set -u
export PATH="/d/apps/xpack-riscv-none-elf-gcc-12.2.0-3/bin:/d/apps/Build-Tools/2.11-20180428-1604/bin:/d/apps/xpack-qemu-riscv-9.2.4-1/bin:$PATH"
cd "$(dirname "$0")"

IN=${1:-tests/cmd.txt}
RUN=${2:-25}
IMG=build/nvme.img
OUT=build/run.log
if [ "${LBA4K:-0}" = "1" ]; then
  LBA_OPT=",logical_block_size=4096,physical_block_size=4096"
else
  LBA_OPT=""
fi

mkdir -p build
if [ ! -f "$IMG" ]; then
  dd if=/dev/zero of="$IMG" bs=1M count=16 >/dev/null 2>&1
fi
rm -f "$OUT"

# The serial chardev is muxed onto stdio; the monitor is disabled so typed
# bytes all reach the guest UART. Commands are sent one per line, slowly.
# The feeder stays open until the run ends, then the pipeline is torn down
# by its recorded pid (avoiding "timeout", whose resolution is ambiguous on
# Windows hosts).
( sleep 3; while IFS= read -r line; do printf '%s\n' "$line"; sleep 0.5; done < "$IN"; sleep "$RUN" ) | \
qemu-system-riscv32 -name s038-run_test \
  -machine virt,aclint=on,aia=aplic-imsic -net none \
  -nographic -smp 1 \
  -chardev stdio,id=con,mux=on -serial chardev:con -monitor none \
  -drive if=none,id=nvme0,file="$IMG",format=raw \
  -device nvme,drive=nvme0,serial=deadbeef,bus=pcie.0,addr=4${LBA_OPT} \
  -bios build/demo.bin > "$OUT" 2>&1 &
JOB=$!

sleep "$RUN"
# Kill the pipeline job. MSYS kill only reaches the shell wrapper; the
# native qemu.exe is matched by its unique -name marker instead.
kill -9 "$JOB" 2>/dev/null
powershell -NoProfile -Command "Get-CimInstance Win32_Process -Filter \"name='qemu-system-riscv32.exe'\" | Where-Object { \$_.CommandLine -like '*s038-run_test*' } | ForEach-Object { Stop-Process -Id \$_.ProcessId -Force }" >/dev/null 2>&1
wait "$JOB" 2>/dev/null

sed -i 's/\r$//' "$OUT"
cat "$OUT"