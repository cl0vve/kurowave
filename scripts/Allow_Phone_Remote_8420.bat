@echo off
setlocal
echo ===================================================
echo  KuroWave Phone Remote Firewall Helper (TCP 8420)
echo ===================================================
echo.
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo [ERROR] Administrator privileges required.
    echo Right-click this file and select "Run as administrator".
    echo.
    pause
    exit /b 1
)

netsh advfirewall firewall delete rule name="KuroWave Radio Remote (TCP 8420)" >nul 2>&1
netsh advfirewall firewall add rule name="KuroWave Radio Remote (TCP 8420)" dir=in action=allow protocol=TCP localport=8420 profile=any
if %errorlevel% neq 0 (
    echo [ERROR] Failed to add Windows Firewall rule.
    pause
    exit /b 1
)

echo [OK] Inbound TCP port 8420 is now allowed for Private and Public Wi-Fi profiles.
echo.
echo Open one of these URLs on your phone browser (same Wi-Fi):
for /f "tokens=2 delims=:" %%A in ('ipconfig ^| findstr /R /C:"IPv4 Address"') do (
    for /f "tokens=* delims= " %%B in ("%%A") do echo   http://%%B:8420
)
echo.
pause
