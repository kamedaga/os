#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
adapter="$repo_root/userland/kobox2_adapter"
gpud="$repo_root/userland/gpud"
sandbox="$repo_root/kobox2/linux-sandbox/kobox"
protocol="$repo_root/kobox2/protocol"
out="${1:-$repo_root/.artifacts/gpud/sandbox.elf}"
[[ $# == 0 ]] || shift
arena_lazy=0
lazy_profile=
resident_stress=0
gates=0
device=1
dma_profile=0
scheduler_diagnostic=0
clock_timespec_bench=0
usb_hid=0
net=0
wifi=0
audio=0
amdgpu=0
i915=0
block=0
filesystem=0
ps2=0
power=0
touchpad=0
vt=0
pty=0
fs_profile=0
fs_owner_publish=0
cache_preflight=0
no_clock_page=0
tail_trace=0
for argument in "$@"; do
  case "$argument" in
    --foundation-gates) gates=1 ;;
    --no-device) device=0 ;;
    --dma-profile) dma_profile=1 ;;
    --scheduler-diagnostic) scheduler_diagnostic=1 ;;
    --clock-timespec-bench) clock_timespec_bench=1 ;;
    --usb-hid) usb_hid=1 ;;
    --usb-storage) usb_hid=1; block=1 ;;
    --nvme) block=1 ;;
    --storage) filesystem=1 ;;
    --lazy-arena) arena_lazy=1 ;;
    --lazy-arena=storage|--lazy-arena=gpu|--lazy-arena=wifi)
      arena_lazy=1; lazy_profile=${argument#*=} ;;
    --resident-stress) resident_stress=1 ;;
    --i2c-touchpad) power=1; touchpad=1 ;;
    --acpi-power) power=1; device=0 ;;
    --ps2) ps2=1; device=0 ;;
    --pty) pty=1; device=0 ;;
    --vt) vt=1; device=0 ;;
    --fs-profile) fs_profile=1 ;;
    --fs-owner-publish) fs_owner_publish=1 ;;
    --virtio-net|--net) net=1 ;;
    --wifi) net=1; wifi=1 ;;
    --virtio-sound) audio=1 ;;
    --amdgpu) amdgpu=1 ;;
    --i915) i915=1 ;;
    --cache-preflight) cache_preflight=1 ;;
    --no-clock-page) no_clock_page=1 ;;
    --tail-trace) tail_trace=1 ;;
    *) echo "Unknown sandbox build argument: $argument" >&2; exit 2 ;;
  esac
done
# Preserve the old storage opt-in. Device profiles require an explicit name.
if (( arena_lazy )); then
  case "$lazy_profile" in
    ""|storage) (( filesystem )) || { echo '--lazy-arena requires --storage; use --lazy-arena=gpu or wifi for devices' >&2; exit 2; } ;;
    gpu) (( amdgpu || i915 || (device && !usb_hid && !net && !audio && !block && !filesystem && !ps2) )) || { echo 'lazy GPU requires a GPU profile' >&2; exit 2; } ;;
    wifi) (( wifi )) || { echo 'lazy Wi-Fi requires --wifi' >&2; exit 2; } ;;
  esac
fi
# Input controllers and wireless usually need only a fraction of their RAM
# budget. Populate the remainder as their hosted allocator consumes pages.
if (( touchpad || ps2 || (usb_hid && block) || wifi )); then arena_lazy=1; fi
if (( resident_stress && !arena_lazy )); then
  echo '--resident-stress requires an opted-in lazy arena' >&2; exit 2
fi
mkdir -p "$(dirname "$out")"
sources=("$adapter/sandbox_main.c" "$adapter/runtime.c" "$adapter/runtime_native.c" "$adapter/signal_native.c" "$adapter/entry.S"
  "$adapter/native.c" "$adapter/wait.c" "$adapter/fiber.S" "$adapter/machine.c" "$adapter/image.c" "$adapter/image_native.c" "$adapter/exception.c"
  "$adapter/boot.c" "$adapter/package.c" "$adapter/module_package.c"
  "$adapter/lifecycle.c" "$adapter/ipc.c" "$adapter/bootstrap.c"
  "$sandbox/boot/package.c" "$sandbox/boot/fixed_image.c" "$sandbox/arch/x86_64/elf.c"
  "$sandbox/machine/domain.c" "$sandbox/boot/core.c"
  "$protocol/src/closure_manifest.c" "$protocol/src/resource_grant.c" "$protocol/src/sha256.c")
if (( !filesystem && !pty )); then sources+=("$repo_root/userland/libpacha/src/syscall.c"); fi
if (( vt )); then
  (( !usb_hid && !net && !amdgpu && !i915 && !audio && !block && !filesystem && !ps2 && !gates )) || exit 2
  sources[0]="$sandbox/boot/vt_native.c"
fi
if (( arena_lazy && !filesystem )); then
  sources+=("$repo_root/userland/libipc/src/ipc.c")
fi
link_inputs=()
extra_dependencies=()
if (( usb_hid + net + amdgpu + i915 + audio > 1 )); then
  echo 'select one sandbox device profile' >&2; exit 2
fi
if (( block == 1 && (net == 1 || amdgpu == 1 || i915 == 1 || audio == 1) )); then
  echo 'block service needs USB or NVMe PCI profile' >&2; exit 2
fi
if (( filesystem == 1 && (block == 1 || net == 1 || amdgpu == 1 || i915 == 1 || audio == 1 || usb_hid == 1 || device == 0) )); then
  echo 'filesystem service requires its storage PCI profile' >&2; exit 2
fi
if [[ ( "$usb_hid" == 1 || "$net" == 1 || "$amdgpu" == 1 || "$i915" == 1 || "$audio" == 1 || "$block" == 1 ) && "$device" != 1 ]]; then
  echo 'hosted PCI profile requires a granted PCI device' >&2; exit 2
fi
if [[ "$cache_preflight" == 1 && "$amdgpu" != 1 ]]; then
  echo 'cache preflight requires the AMDGPU sandbox log profile' >&2; exit 2
fi
flags=(-DKB2_SHA256_X86_ACCEL -DPH_RESIDENT_STRESS="$resident_stress" -DPH_ARENA_LAZY="$arena_lazy" -DPH_SANDBOX_DEVICE="$device" -DPH_SANDBOX_USB_HID="$usb_hid"
  -DPH_SANDBOX_AUDIO="$audio" -DPH_SANDBOX_NET="$net" -DPH_SANDBOX_AMDGPU="$amdgpu"
  -DPH_SANDBOX_WIFI="$wifi" -DPH_SANDBOX_I915="$i915"
  -DPH_SANDBOX_BLOCK="$block"
  -DPH_SANDBOX_FS="$filesystem"
  -DPH_SANDBOX_POWER="$power" -DPH_SANDBOX_TOUCHPAD="$touchpad"
  -DPH_SANDBOX_PS2="$ps2"
  -DPH_CACHE_PREFLIGHT="$cache_preflight")
if (( power )); then
  (( !usb_hid && !net && !amdgpu && !i915 && !audio && !block && !filesystem && !ps2 && !vt && !gates )) || exit 2
  sources+=("$repo_root/userland/libpacha/src/log.c" "$adapter/power_native.c")
fi
if (( ps2 )); then
  if (( usb_hid + net + amdgpu + i915 + audio + block + filesystem )); then
    echo 'PS/2 selects its own platform controller profile' >&2; exit 2
  fi
  sources+=("$adapter/ps2_native.c" "$adapter/usb_input_service.c")
fi
if [[ "$dma_profile" == 1 ]]; then
  flags+=(-DPH_DMA_PROFILE=1)
fi
if [[ "$scheduler_diagnostic" == 1 ]]; then
  flags+=(-DPH_SCHED_DIAGNOSTIC=1)
fi
if [[ "$tail_trace" == 1 ]]; then
  if [[ "$filesystem" != 1 ]]; then echo '--tail-trace requires --storage' >&2; exit 2; fi
  flags+=(-DPH_TAIL_TRACE=1)
  sources+=("$adapter/tail_trace.c")
fi
if [[ "$fs_profile" == 1 ]]; then
  if [[ "$filesystem" != 1 ]]; then echo '--fs-profile requires --storage' >&2; exit 2; fi
  flags+=(-DPH_FS_STORAGE_PROFILE=1)
fi
if [[ "$fs_owner_publish" == 1 ]]; then
  if [[ "$filesystem" != 1 ]]; then echo '--fs-owner-publish requires --storage' >&2; exit 2; fi
  # Controlled comparison with the same core/header; never a wire fallback.
  flags+=(-DPH_FS_OWNER_PUBLISH=1)
fi
if [[ "$clock_timespec_bench" == 1 ]]; then
  flags+=(-DPH_CLOCK_TIMESPEC_BENCH=1)
fi
# Comparison control only: keep every monotonic read on CLOCK_READ.
if [[ "$no_clock_page" == 1 ]]; then
  flags+=(-DPH_CLOCK_PAGE_DISABLED=1)
fi
if [[ "$gates" == 1 ]]; then
  flags+=(-DPH_SANDBOX_FOUNDATION_GATES=1 -DPH_CHAPTER2_CORE=1)
  sources+=("$adapter/foundation.c" "$adapter/chapter2.c" "$repo_root/tests/kobox2_native_mapping.c")
fi
if [[ "$device" == 1 ]]; then
  sources+=("$adapter/device_grant.c" "$adapter/device.c" "$adapter/device_pci.c"
    "$adapter/device_dma.c" "$adapter/device_irq.c" "$adapter/device_irq_queue.c")
  if (( usb_hid || touchpad )); then
    if (( !power )); then sources+=("$repo_root/userland/libpacha/src/log.c"); fi
    sources+=("$adapter/usb_input_service.c")
    if [[ "$block" == 1 ]]; then
      sources+=("$adapter/usb_storage_service.c")
    fi
  elif [[ "$audio" == 1 ]]; then
    sources+=("$adapter/audio_service.c")
  elif [[ "$net" == 1 ]]; then
    sources+=("$adapter/net_frame_service.c")
    if [[ "$wifi" == 1 ]]; then
      sources+=("$adapter/firmware_bundle.c" "$adapter/entropy.c" "$repo_root/userland/libpacha/src/log.c")
      bash "$repo_root/pack/scripts/build_kobox_userspace_support.sh"
      support="$repo_root/.artifacts/kobox2-userspace-support"
      supplicant="$repo_root/.artifacts/kobox2-wifi-production/userspace/wpa_supplicant"
      test -f "$supplicant" || {
        echo 'Build the verified Wi-Fi supplicant before its native sandbox' >&2; exit 1;
      }
      flags+=(-DPH_VM_USER_PROCESS=1)
      for unit in wifi_host vm vm_process vm_syscall vm_context vm_execution vm_lpr vm_memory vm_clone exec_image exec_fault; do
        sources+=("$adapter/$unit.c")
      done
      sources+=("$repo_root/userland/personality/linux/runtime/lpr_zpoline.c"
        "$support/guardian_image.S" "$out.wifi-images.S")
      link_inputs+=("$support/decoder.a")
      extra_dependencies+=("$support/decoder.a" "$support/bootstrap.elf"
        "$support/guardian.elf" "$supplicant"
        "$repo_root/pack/scripts/build_kobox_userspace_support.sh")
      cat > "$out.wifi-images.S" <<EOF
.section .rodata.ph_wifi_images,"a",@progbits
.balign 16
.global ph_wifi_bootstrap_start, ph_wifi_bootstrap_end
ph_wifi_bootstrap_start:
.incbin "$support/bootstrap.elf"
ph_wifi_bootstrap_end:
.balign 16
.global ph_wifi_program_start, ph_wifi_program_end
ph_wifi_program_start:
.incbin "$supplicant"
ph_wifi_program_end:
.section .note.GNU-stack,"",@progbits
EOF
    fi
  elif [[ "$amdgpu" == 1 || "$i915" == 1 ]]; then
    sources+=("$adapter/firmware_bundle.c" "$repo_root/userland/libpacha/src/log.c")
  elif [[ "$block" == 1 ]]; then
    :
  elif [[ "$filesystem" == 1 ]]; then
    sources+=("$adapter/fs_queue.c" "$adapter/pager_native.c" "$repo_root/userland/kobox2_owner/fs_channel.c"
      "$protocol/src/filesystem.c" "$protocol/src/virtqueue.c"
      "$protocol/src/virtqueue_memory.c" "$protocol/arch/x86_64/virtqueue_atomic.c"
      "$protocol/src/protocol.c")
  else
    sources+=("$adapter/gpu_query.c" "$adapter/gpu_bar.c" "$sandbox/boot/drm_query.c"
      "$adapter/gpu_session_service.c" "$gpud/gpu_sessions.c"
      "$protocol/src/gpu_session.c" "$adapter/gpu_queue.c"
      "$gpud/gpu_channel.c" "$protocol/src/virtqueue.c"
      "$protocol/src/virtqueue_memory.c"
      "$protocol/arch/x86_64/virtqueue_atomic.c" "$protocol/src/gpu.c"
      "$protocol/src/gpu_completion.c" "$protocol/src/protocol.c")
  fi
  if [[ "$block" == 1 ]]; then
    sources+=("$adapter/block_service.c" "$protocol/src/block_device.c")
  fi
  if [[ "$amdgpu" == 1 || "$i915" == 1 ]]; then
    sources+=("$adapter/gpu_query.c" "$adapter/gpu_bar.c" "$sandbox/boot/drm_query.c"
      "$adapter/gpu_session_service.c" "$gpud/gpu_sessions.c"
      "$protocol/src/gpu_session.c" "$adapter/gpu_queue.c"
      "$gpud/gpu_channel.c" "$protocol/src/virtqueue.c"
      "$protocol/src/virtqueue_memory.c"
      "$protocol/arch/x86_64/virtqueue_atomic.c" "$protocol/src/gpu.c"
      "$protocol/src/gpu_completion.c" "$protocol/src/protocol.c")
  fi
fi
compiler="${CAPOS_FREESTANDING_CC:-clang}"
link_mode=-static-pie
if (( pty )); then
  (( !vt && !power && !filesystem && !gates && !ps2 && !usb_hid && !net && !block && !audio && !i915 && !amdgpu )) || exit 2
  sdk="${PACHA_SDK:?Set PACHA_SDK to the native SDK directory}"
  core="${KOBOX_PTY_CORE:?Set KOBOX_PTY_CORE to the console core}"
  term="$repo_root/userland/termd/native"
  sources[0]="$term/worker.c"
  flags+=(-DPH_SANDBOX_PTY=1)
  link_mode=-static
  flags+=(-Wl,--image-base=0x1000000)
  "$compiler" -ffreestanding -fno-stack-protector -mno-red-zone -O2 -Wall -Wextra -Werror \
    -I "$sdk/include" -I "$sandbox" -I "$adapter" -c "$term/service.c" -o "$out.service.o"
  cat > "$out.core.S" <<EOF
.section .rodata
.global term_core, term_core_end
term_core:
.incbin "$core"
term_core_end:
.section .note.GNU-stack,"",@progbits
EOF
  link_inputs+=("$out.core.S" "$out.service.o" "$sdk/lib/libcapsule.a" "$sdk/lib/libipc.a" "$sdk/lib/libpacha.a")
  extra_dependencies+=("$core" "$term/service.c" "$sandbox/boot/pty_service.h" "${link_inputs[@]:2}")
fi
compile_flags=(-target x86_64-linux-gnu -fuse-ld=lld -nostdlib "$link_mode"
  -ffreestanding -fno-builtin -fno-stack-protector -fPIE -mno-red-zone -std=c11 -O2 -g
  -Wall -Wextra -Werror "${flags[@]}" -I "$sandbox" -I "$adapter"
  -I "$repo_root/userland/libpacha/include" -I "$repo_root/userland/libipc/include"
  -I "$repo_root/userland/personality/include"
  -I "$repo_root/userland/personality/linux/decoder"
  -I "$protocol/include" -I "$protocol/generated/include")
"$compiler" "${compile_flags[@]}" "${sources[@]}" "${link_inputs[@]}" \
  -Wl,-e,_start,-z,noexecstack -o "$out"
# One driver link compiles many translation units, and a shared -MF keeps only
# the last one. Emit one dependency file per source, then merge them into
# "$out.d" for the build system.
deps_dir="$out.deps"
rm -rf "$deps_dir"
mkdir -p "$deps_dir"
tu_depfiles=()
for source in "${sources[@]}"; do
  relative="${source#"$repo_root/"}"
  depfile="$deps_dir/${relative//\//-}.d"
  "$compiler" "${compile_flags[@]}" -MD -MF "$depfile" -MT "$out" \
    -Wno-unused-command-line-argument -E "$source" -o /dev/null
  tu_depfiles+=("$depfile")
done
if grep -q '\\ ' "${tu_depfiles[@]}"; then
  echo 'build-sandbox.sh: dependency paths with spaces are not supported' >&2; exit 1
fi
mapfile -t dependencies < <(
  {
    sed -e 's/\\$//' "${tu_depfiles[@]}" | tr -s ' \t' '\n\n' | grep -v -e ':$' -e '^$'
    printf '%s\n' "$0" "$repo_root/tests/check_kobox2_notification_fp.py"
    if ((${#extra_dependencies[@]})); then printf '%s\n' "${extra_dependencies[@]}"; fi
  } | xargs -d '\n' realpath -m -s -- | sort -u
)
{
  printf '%s:' "$out"
  printf ' \\\n  %s' "${dependencies[@]}"
  printf '\n'
} > "$out.d.tmp"
mv "$out.d.tmp" "$out.d"
if nm "$out" | rg ' [Tt] (kb2_controller_|kb2_closure_builder_|gpud_)'; then
  echo 'Controller code leaked into the GPL sandbox' >&2; exit 1
fi
# The direct notification ABI relies on the entire fast-path callgraph being
# GPR-only, including compiler prologues and the current-task helper.
python3 "$repo_root/tests/check_kobox2_notification_fp.py" "$out" \
  > "$out.notification-fp.jsonl"
# Record exactly the files this ELF was compiled from: every source, every
# header a translation unit included, and the build scripts.
sha256sum "${dependencies[@]}" >"$out.sources.sha256"
