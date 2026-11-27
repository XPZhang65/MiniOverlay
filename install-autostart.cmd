@echo off
rem Registers MiniOverlay to start at logon with admin rights (no UAC prompt each time).
rem Run once. Use uninstall-autostart.cmd to remove.
net session >nul 2>&1 || (powershell -NoProfile -Command "Start-Process -Verb RunAs -FilePath '%~f0'" & exit /b)
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$a = New-ScheduledTaskAction -Execute '%~dp0MiniOverlay.exe' -Argument '--elevated';" ^
  "$t = New-ScheduledTaskTrigger -AtLogOn -User $env:USERNAME;" ^
  "$p = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType Interactive -RunLevel Highest;" ^
  "$s = New-ScheduledTaskSettingsSet -ExecutionTimeLimit 0 -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -Priority 7;" ^
  "Register-ScheduledTask -TaskName 'MiniOverlay' -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null;" ^
  "Start-ScheduledTask -TaskName 'MiniOverlay'; 'MiniOverlay autostart installed.'"
pause
