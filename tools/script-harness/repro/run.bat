@echo off
REM Builds and runs decoder_rel8_narrowing.cpp in five configurations and prints the branch target
REM each one computes for body offset 121. The correct answer is 97; the rows printing 353 are the
REM defect the shipped decoder is written to avoid.
REM
REM Usage:  tools\script-harness\repro\run.bat  [path to vcvars64.bat]
setlocal
set VCVARS=%~1
if "%VCVARS%"=="" for /f "usebackq delims=" %%i in (`powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\find_vcvars.ps1"`) do set "VCVARS=%%i"
if not exist "%VCVARS%" (
  echo NOT-RUN: the product toolchain is unavailable at "%VCVARS%".
  exit /b 2
)
call "%VCVARS%" >nul || exit /b 3
cd /d "%~dp0"
cl 2>&1 | findstr /C:"Version"

call :one "/Od"
call :one "/O1"
call :one "/O2"
call :one "/O2 /GL"
call :one "/O2 /DDEAD_STORE"
del /q r.exe r.obj 2>nul
endlocal
exit /b 0

:one
cl /nologo /std:c++20 /W4 /WX /permissive- /EHsc %~1 /Fe:r.exe /Fo:r.obj decoder_rel8_narrowing.cpp >nul || exit /b 4
set /p ="%~1  " <nul
.\r.exe | findstr /C:"addr=121"
exit /b 0
