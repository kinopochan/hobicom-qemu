@echo off
rem hobicom QEMU launcher example. Put sd.img (SD card image) in this folder.
rem -smp 8 -m 256M matches the real machine (8 CPUs, 256MB DDR3).
cd /d %~dp0
qemu-system-sh4eb.exe -M hobicom ^
  -smp 8 -m 256M ^
  -bios sdboot.bin ^
  -drive if=sd,file=sd.img,format=raw ^
  -display sdl ^
  -audiodev sdl,id=snd -machine hobicom,audiodev=snd ^
  -serial stdio
