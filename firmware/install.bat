@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo.
echo  === Умный домик для Лимона — установка прошивки ===
echo.
echo  Подключите Wemos D1 Mini по USB-кабелю.
echo  Если порт не виден, установите драйвер CH340 / CP210x.
echo.

set PORT=%~1
if "%PORT%"=="" (
  for /f "usebackq delims=" %%p in (`powershell -NoProfile -Command "Get-CimInstance -Class Win32_PnPEntity | Where-Object { $_.Name -match 'COM\d+' } | ForEach-Object { if ($_.Name -match '(COM\d+)') { $matches[1] } }"`) do set PORT=%%p
)
if "%PORT%"=="" set /p PORT=Введите COM-порт (например COM3):

echo.
echo  Порт: %PORT%
echo  Прошивка -^> 0x000000, файловая система -^> 0x300000
echo.
esptool.exe --chip esp8266 --port %PORT% --baud 460800 --before default_reset --after hard_reset write_flash 0x0 firmware.bin 0x300000 littlefs.bin
if errorlevel 1 (
  echo.
  echo  Ошибка установки. Проверьте, что устройство подключено
  echo  и COM-порт указан верно: %PORT%
) else (
  echo.
  echo  Установка завершена. Нажмите кнопку Reset на плате
  echo  и подключитесь к Wi-Fi сети "Lemon home AP".
)
echo.
pause