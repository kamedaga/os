@echo off
setlocal
cd /d "%~dp0"
set "root=%TEMP%\win7-lpr-%RANDOM%-%RANDOM%"
mkdir "%root%" || exit /b 1
echo NTFS test directory: %root%
copy /y fixture\message.txt "%root%\seed.txt" >nul || exit /b 1
call :box mkdir /work /out || exit /b 1
call :box cp /seed.txt /work/message.txt || exit /b 1
call :box cp /seed.txt /work/renamed.txt || exit /b 1
call :box mv /work/message.txt /work/renamed.txt || exit /b 1
call :box cp /seed.txt /work/日本語.txt || exit /b 1
call :box ln /work/renamed.txt /work/hard.txt || exit /b 1
call :box ln -s renamed.txt /work/sym.txt || exit /b 1
call :box ls -li /work || exit /b 1
call :box tar -cf /work.tar /work || exit /b 1
call :box tar -xf /work.tar -C /out || exit /b 1
call :box cmp /seed.txt /out/work/renamed.txt || exit /b 1
call :box cmp /seed.txt /out/work/hard.txt || exit /b 1
call :box cmp /seed.txt /out/work/日本語.txt || exit /b 1
call :box test /out/work/renamed.txt -ef /out/work/hard.txt || exit /b 1
call :box test -L /out/work/sym.txt || exit /b 1
call :box readlink /work/sym.txt >"%root%\source-link.txt" || exit /b 1
call :box readlink /out/work/sym.txt >"%root%\restored-link.txt" || exit /b 1
fc /b "%root%\source-link.txt" "%root%\restored-link.txt" || exit /b 1
type "%root%\restored-link.txt"
call :box cmp /seed.txt /out/work/sym.txt || exit /b 1
call :box rm /work.tar || exit /b 1
echo BusyBox VFS passed
exit /b 0

:box
lpr.exe --root "%root%" -- busybox.elf %*
if errorlevel 1 echo Failed: %*
exit /b %errorlevel%
