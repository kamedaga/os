@echo off
cd /d "%~dp0"
lpr.exe --env DISPLAY=127.0.0.1:0 --env GDK_BACKEND=x11 --env GSETTINGS_BACKEND=memory gtk3-demo.elf %*
echo gtk3-demo exit: %errorlevel%
