@echo off
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
schtasks /delete /tn "MiniOverlay" /f
taskkill /im MiniOverlay.exe /f >nul 2>&1
pause
