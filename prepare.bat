@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo.
echo  === Сборка прошивки и файловой системы ===
echo.
python -m platformio run -e d1_mini || goto :err
python -m platformio run -e d1_mini -t buildfs || goto :err
if not exist firmware mkdir firmware
copy /y ".pio\build\d1_mini\firmware.bin" "firmware\firmware.bin" >nul || goto :err
copy /y ".pio\build\d1_mini\littlefs.bin" "firmware\littlefs.bin" >nul || goto :err
if not exist firmware\esptool.exe (
  echo.
  echo  ВНИМАНИЕ: firmware\esptool.exe отсутствует.
  echo  Соберите его один раз скриптом tools\make_esptool.bat,
  echo  иначе install.bat не сможет прошить устройство.
)
echo.
echo  Готово. Папка firmware\ — portable-установщик:
echo  запустите в ней install.bat на компьютере с устройством.
echo.
pause
exit /b 0
:err
echo.
echo  Ошибка сборки. Проверьте, что установлены Python и PlatformIO.
pause
exit /b 1