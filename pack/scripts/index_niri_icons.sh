#!/bin/sh
# Run on unpacked theme directories in the PachaOS niri staging tree.
# Install the generated cache after the theme assets so Qt accepts its mtime.
set -eu

if [ "$#" -eq 0 ]; then
    echo "usage: $0 STAGED_THEME_DIR..." >&2
    exit 2
fi
for theme do
    # A split Nix package may provide icons while another owns index.theme.
    gtk-update-icon-cache --force --index-only --ignore-theme-index "$theme"
    gtk-update-icon-cache --validate "$theme"
    touch -r "$theme" "$theme/icon-theme.cache"
done
