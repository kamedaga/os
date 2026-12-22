#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "$0")/.." && pwd)"
if [[ -z "${IN_NIX_SHELL:-}" ]]; then
    exec nix develop "$repo_root" --command bash "$0" "$@"
fi
source_tree="$repo_root/kobox2/linux-sandbox"
output="$repo_root/.artifacts/termd-vt"
if [[ "${1:-}" == --pty ]]; then
    output="$repo_root/.artifacts/termd-native"
fi
canonical="$output/canonical"
jobs="${JOBS:-${PACGO_BUILD_JOBS:-8}}"
mkdir -p "$canonical"
entry="$(python3 "$source_tree/kobox/boot/prepare_kconfig.py" \
    --source-tree "$source_tree" --build-dir "$canonical")"
make -C "$source_tree" O="$canonical" ARCH=x86 LLVM=-18 KBUILD_KCONFIG="$entry" tinyconfig
"$source_tree/scripts/kconfig/merge_config.sh" -m -r -O "$canonical" \
    "$canonical/.config" "$source_tree/kobox/task/config" \
    "$source_tree/kobox/boot/config" "$source_tree/kobox/boot/console.config" \
    "$source_tree/kobox/boot/vt.config"
make -C "$source_tree" O="$canonical" ARCH=x86 LLVM=-18 KBUILD_KCONFIG="$entry" olddefconfig
for feature in UNIX98_PTYS TTY VT VT_CONSOLE DUMMY_CONSOLE; do
    rg -qx "CONFIG_$feature=y" "$canonical/.config"
done
if rg -q '^CONFIG_(VGA_CONSOLE|SERIO_I8042|SERIO_SERPORT|KEYBOARD_ATKBD|MOUSE_PS2)=y' "$canonical/.config"; then
    echo 'VT worker has no physical VGA/PS2/serial authority' >&2
    exit 1
fi
make -C "$source_tree" O="$canonical" ARCH=x86 LLVM=-18 KBUILD_KCONFIG="$entry" -j"$jobs" vmlinux
identity="$(sha256sum "$canonical/.config" "$canonical/vmlinux" "$canonical/vmlinux.a" | sha256sum | cut -d' ' -f1)"
provider="$output/providers/$identity"
python3 "$source_tree/kobox/boot/build_boot_runtime.py" \
    --source-tree "$source_tree" --canonical-build-dir "$canonical" \
    --provider-build-dir "$provider" --output-dir "$output/runtime" \
    --device-profile console --link --ld ld.lld-18 --jobs "$jobs"
printf '%s\n' "${provider#"$repo_root/"}" > "$output/provider-kbuild-dir"
if [[ "${1:-}" == --pty ]]; then
    nm "$output/runtime/linux-boot-runtime.so" | grep ' T kobox_linux_pty_request$'
    install -m 0555 "$output/runtime/linux-boot-runtime.so" "$output/core.so"
    exit 0
fi
bash "$repo_root/userland/kobox2_adapter/build-sandbox.sh" "$output/termd-vt.elf" --vt
staging="$output/root"
mkdir -p "$staging/usr/lib/kobox"
install -m 0555 "$output/termd-vt.elf" "$staging/usr/lib/kobox/termd-vt.elf"
install -m 0555 "$output/runtime/linux-boot-runtime.so" "$staging/usr/lib/kobox/termd-vt.so"
python3 - "$output/runtime/machine-bindings.json" <<'PY'
import json,sys
data=json.load(open(sys.argv[1]))
assert not data["with_gates"]
assert "kobox/boot/vt_service.c" in data["support_sources"]
assert not any("fs_service.c" in x or "drm_service.c" in x for x in data["support_sources"])
PY
destination="$repo_root/.artifacts/userland-fixtures/termd-vt-root"
mkdir -p "$(dirname "$destination")"
rm -rf "$destination"
mv "$staging" "$destination"
