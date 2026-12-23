@echo off
chcp 65001 >nul
rem Пересобирает portable esptool.exe (нужен Python + pip, один раз на машине разработчика).
cd /d "%~dp0.."
python -m pip install --quiet pyinstaller esptool || goto :err
python -m PyInstaller --onefile --console --name esptool ^
  --distpath firmware --workpath .pio\pyinst --specpath .pio ^
  --collect-submodules esptool --collect-submodules ecdsa --collect-submodules serial ^
  tools\esptool_entry.py || goto :err
echo esptool.exe собран в папке firmware\
pause
exit /b 0
:err
echo Ошибка сборки. Проверьте, что установлены Python и pip.
pause
exit /b 1