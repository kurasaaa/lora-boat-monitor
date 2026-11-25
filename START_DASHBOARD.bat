@echo off
rem Double-click this file to start the boat dashboard. Keep this window open.
cd /d "%~dp0"
where python >nul 2>nul || (echo Python is not installed. Install it from python.org, tick "Add python.exe to PATH", then try again. & pause & exit /b 1)
echo Checking needed parts (first time can take a minute)...
python -m pip install -q -r requirements.txt || (echo Could not install the needed parts. Check the internet connection. & pause & exit /b 1)
rem Open the browser a few seconds later, once the server is up.
start "" /min cmd /c "timeout /t 4 /nobreak >nul & start http://localhost:5000"
echo.
echo Dashboard: http://localhost:5000   (if Windows asks about the firewall, click Allow)
echo Close this window to stop the dashboard.
echo.
python backend.py
pause
