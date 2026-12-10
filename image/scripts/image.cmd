@echo off
setlocal
call "%USERPROFILE%\qnx800\qnxsdp-env.bat" >nul || exit /b 1
cd /d "%~dp0..\bsp\images\generic-uefi" || exit /b 1
make x86_64-generic-uefi.efi || exit /b 1
mkfatfsimg ../../../config/part_uefi_boot.build part_uefi_boot.img || exit /b 1
mkqnx6fsimg ../../../config/part_qnx_data.build part_qnx_data.img || exit /b 1
diskimage -o ../../../artifacts/disk.img -c ../../../config/disk.cfg -s 131072 || exit /b 1
dumpifs x86_64-generic-uefi.efi > ../../../logs/ifs.txt || exit /b 1
