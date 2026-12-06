@echo off
cd "%~dp0"
if not exist build\throttle mkdir build\throttle
if not exist build\kill mkdir build\kill
gcc -municode -s -nostdlib -shared src\Library.c -Wl,--exclude-all-symbols -lkernel32 -luser32 -lshell32 -ladvapi32 -lwtsapi32 -lntdll -o build\throttle\umpdc.dll
gcc -municode -s -nostdlib -shared -DKILL_MODE src\Library.c -Wl,--exclude-all-symbols -lkernel32 -luser32 -lshell32 -ladvapi32 -lwtsapi32 -lntdll -o build\kill\umpdc.dll
