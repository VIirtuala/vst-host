@echo off
set "APPDIR=%~dp0"
if not exist "%APPDIR%PC_Arranger_Studio.exe" (
  echo Taruh file ini satu folder dengan PC_Arranger_Studio.exe
  pause
  exit /b 1
)
powershell -NoProfile -Command "$d=$env:APPDIR; $s=(New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path ([Environment]::GetFolderPath('Desktop')) 'PC Arranger Studio.lnk')); $s.TargetPath=$d+'PC_Arranger_Studio.exe'; $s.WorkingDirectory=$d; $s.IconLocation=$d+'PC_Arranger_Studio.ico'; $s.Save()"
if errorlevel 1 (echo Gagal membuat shortcut) else (echo Shortcut sudah dibuat di Desktop)
pause
