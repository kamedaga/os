@echo off
cd /d "%~dp0"
lpr.exe dynamic.elf
echo dynamic probe exit: %errorlevel%
lpr.exe dash.elf -c "printf 'hello from dynamic dash\n' && test -f /fixture/message.txt && cd /fixture && pwd"
echo dynamic dash exit: %errorlevel%
