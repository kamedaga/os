#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"
out=.artifacts/userland-fixtures/dbus-system.conf
mkdir -p .artifacts/userland-fixtures
tmp="$(mktemp -d .artifacts/userland-fixtures/dbus-config.XXXXXX)"
trap 'rm -rf "$tmp"' EXIT
# The system bus is shared by desktops. Extract only its pinned APK rather
# than requiring a complete Xfce rootfs to have been built first.
python3 pack/scripts/alpine_packages.py materialize \
  --lock tools/manifests/alpine-xfce-v3.22-x86_64.lock \
  --cache .artifacts/third_party/alpine-xfce-v3.22-x86_64 \
  --package dbus --output "$tmp/root"
source_config="$tmp/root/usr/share/dbus-1/system.conf"
test -f "$source_config"
test "$(grep -c '^[[:space:]]*<user>messagebus</user>[[:space:]]*$' "$source_config")" = 1
# Preserve the distribution's system-bus policy and service configuration.
# The supervisor already assigns messagebus and its groups before execution;
# a second in-daemon setuid/setgroups pass must not require extra authority.
sed -e 's@^[[:space:]]*<user>messagebus</user>[[:space:]]*$@  <!-- Identity is assigned by the CapabilityOS service launcher. -->@' \
    -e 's@<includedir>system.d</includedir>@<includedir>/usr/share/dbus-1/system.d</includedir>@' \
    "$source_config" > "$out"
