@echo off
rem Starts the SmartSort server. The first run also installs what it needs.
cd /d "%~dp0"

if "%GEMINI_API_KEY%"=="" (
  echo GEMINI_API_KEY is not set. See step 1 in README.md, then open a NEW window.
  pause
  exit /b 1
)

if exist ".venv\ready" goto run
echo First run: installing, this needs internet...
py -3 -m venv .venv || goto failed
".venv\Scripts\python.exe" -m pip install -r requirements.txt || goto failed
echo ok> ".venv\ready"

:run
echo Dashboard: http://127.0.0.1:5000   (stop the server with Ctrl+C)
".venv\Scripts\python.exe" smartsort_gemini_bridge.py
pause
exit /b

:failed
echo Setup failed. Check that Python 3.11 or newer is installed and that you are online.
pause
exit /b 1
