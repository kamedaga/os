#!/bin/sh
# Start the installed relay with an empty /run, a real D-Bus and its proxy.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
exec bwrap --unshare-user --uid 0 --gid 0 --unshare-pid --die-with-parent \
    --ro-bind / / --proc /proc --dev /dev --tmpfs /run --tmpfs /usr/local \
    --dir /usr/local/libexec \
    --ro-bind "$root/pack/wifi/supplicant-bus-relay.py" /usr/local/libexec/pacha-supplicant-bus-relay.py \
    -- sh -eu -c '
        unset XDG_RUNTIME_DIR
        "$1" &
        relay=$!
        mkdir -p /run/dbus
        dbus-daemon --session --fork --address=unix:path=/run/dbus/system_bus_socket
        mkdir -p -m 700 /run/pachaos/wifi
        cd /run/pachaos/wifi
        for attempt in $(seq 1 50); do
            if [ -S supplicant-bus.sock ]; then break; fi
            kill -0 "$relay"
            sleep 0.1
        done
        test -S supplicant-bus.sock
        test -p from-guest
        test -p to-guest
        test "$(stat -c %a from-guest)" = 600
        test "$(stat -c %a to-guest)" = 600
        echo "cold start: relay created both FIFOs and opened the proxy socket"
    ' sh "$root/pack/wifi/start-supplicant-relay"
