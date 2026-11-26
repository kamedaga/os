#!/bin/sh
# Development session entry point; authentication is added separately.
set -eu

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/cmd
export HOME="${HOME:-/root}" USER="${USER:-root}" LOGNAME="${LOGNAME:-$USER}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(/bin/busybox id -u)}"
export XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=KDE DESKTOP_SESSION=plasma
export LANG="${LANG:-C.UTF-8}"
# startplasma puts look-and-feel defaults ahead of system XDG defaults.
# Initialize only a fresh profile so existing theme choices remain intact.
if [ ! -e "$HOME/.config/plasmarc" ] && [ ! -L "$HOME/.config/plasmarc" ]; then
    /bin/busybox mkdir -p "$HOME/.config"
    /bin/busybox cp /etc/skel/.config/plasmarc "$HOME/.config/plasmarc"
fi
/bin/busybox mkdir -p "$XDG_RUNTIME_DIR"
/bin/busybox chmod 0700 "$XDG_RUNTIME_DIR"

# Do not inherit the Sway fixtures' software renderer or a host X11 socket.
unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET QT_QPA_PLATFORM
unset WLR_BACKENDS WLR_RENDERER WLR_RENDERER_ALLOW_SOFTWARE
unset LIBGL_ALWAYS_SOFTWARE GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE
unset LIBSEAT_BACKEND SEATD_SOCK SEATD_VTBOUND
exec /usr/bin/dbus-run-session -- /usr/bin/startplasma-wayland "$@"
