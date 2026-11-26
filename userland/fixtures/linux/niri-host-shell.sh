#!/bin/sh
# Ghostty's Nix GTK modules target glibc. Host programs use Alpine's modules.
unset GIO_EXTRA_MODULES GDK_PIXBUF_MODULE_FILE GI_TYPELIB_PATH GTK_PATH
unset GTK_IM_MODULE_FILE GSETTINGS_SCHEMA_DIR
unset LIBGL_DRIVERS_PATH GBM_BACKENDS_PATH __EGL_VENDOR_LIBRARY_FILENAMES
export XDG_DATA_DIRS=/usr/local/share:/usr/share
export XCURSOR_THEME=Adwaita
exec /bin/bash "$@"
