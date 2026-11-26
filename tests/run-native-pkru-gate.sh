#!/usr/bin/env bash
# Boot-only image: no rootfs disk is copied or attached.
# Runs twice: TCG with PKU (gate enforced) and the default CPU without PKU
# (gate creation refused). Real-hardware PKU is checked separately.
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/.." && pwd)"
out="$repo_root/.artifacts/tests/native-pkru-gate"
bash "$repo_root/tests/build-native-pkru-gate.sh"
(cd "$repo_root/kernel" && zig build limine)
# The kernel requires a bootfs module; this test reads nothing from it.
printf '/srv/pkru-gate/init.elf=%s\n' "$out/native_pkru_gate.elf" >"$out/minimal.bootfs"
(cd "$repo_root/pack" && go run ./cmd/bootfs-image \
  --manifest "$out/minimal.bootfs" --output "$out/bootfs.img")
cp --reflink=auto "$repo_root/.artifacts/limine-boot.img" "$out/boot.img"
mcopy -o -i "$out/boot.img@@2097152" "$repo_root/kernel/zig-out/bin/limine/pacha-kernel.elf" ::/KERNEL.ELF
mcopy -o -i "$out/boot.img@@2097152" "$out/native_pkru_gate.elf" ::/INITAPP.ELF
mcopy -o -i "$out/boot.img@@2097152" "$out/bootfs.img" ::/BOOTFS.IMG
sha256sum "$repo_root/kernel/zig-out/bin/limine/pacha-kernel.elf" "$out/native_pkru_gate.elf" >"$out/inputs.sha256"

run_case() {
  local name=$1 expect=$2; shift 2
  local log="$out/serial-$name.log"
  : >"$log"
  qemu-system-x86_64 -machine q35 "$@" -m 2G \
    -device intel-iommu,intremap=off,aw-bits=48 \
    -drive "file=$out/boot.img,format=raw,if=ide,snapshot=on" -display none \
    -serial "file:$log" -monitor none -no-reboot -net none >"$out/qemu-$name.log" 2>&1 &
  local qemu_pid=$!
  local deadline=$((SECONDS + ${PKRU_GATE_TIMEOUT:-240}))
  while kill -0 "$qemu_pid" 2>/dev/null && [[ "$SECONDS" -lt "$deadline" ]]; do
    if rg -q 'NATIVE_PKRU_GATE=(PASS|FAIL|UNSUPPORTED_PASS)|PANIC|init ELF load failed' "$log"; then break; fi
    sleep 0.5
  done
  if kill -0 "$qemu_pid" 2>/dev/null; then kill "$qemu_pid"; fi
  wait "$qemu_pid" || true
  if ! rg -q "$expect" "$log" || rg -q 'NATIVE_PKRU_GATE=FAIL|PANIC' "$log"; then
    echo "case $name failed:" >&2; tail -60 "$log"; return 1
  fi
  echo "case $name passed: $log"
}
# TCG stops at the AP permission probe with or without PKU (unrelated to
# this test), so the emulated-PKU case runs on one CPU; APs are covered on
# real hardware.
run_case tcg-pku 'NATIVE_PKRU_GATE=PASS' -accel tcg -cpu max -smp 1
# -pku: the case must not depend on whether the build host exposes PKU.
run_case kvm-nopku 'NATIVE_PKRU_GATE=UNSUPPORTED_PASS' -enable-kvm -cpu host,-pku -smp 2
