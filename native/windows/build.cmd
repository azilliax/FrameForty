@echo off
rem SPDX-License-Identifier: GPL-2.0-only
rem Builds FrameForty for Windows (x64) with Microsoft's free Visual Studio Build Tools
rem (workload "Desktop development with C++"). Run it from any Command Prompt:
rem
rem   native\windows\build.cmd          build into native\build\windows
rem   native\windows\build.cmd test     build, then run the engine tests
rem
rem The C++ runtime is linked in (/MT), so the programs need nothing installed on
rem Windows 10 or 11 (no Visual C++ Redistributable).
setlocal enabledelayedexpansion
cd /d "%~dp0\.."

where cl >nul 2>nul
if errorlevel 1 (
  set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
  if not exist "!VSWHERE!" (
    echo Visual Studio Build Tools not found. Install them from https://visualstudio.microsoft.com/downloads/
    echo ^(Tools for Visual Studio ^> Build Tools^), with "Desktop development with C++".
    exit /b 1
  )
  set "VS="
  for /f "usebackq delims=" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
  if not defined VS (
    echo The Build Tools are installed without C++. Add "Desktop development with C++" in the Visual Studio Installer.
    exit /b 1
  )
  call "!VS!\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul
  if errorlevel 1 exit /b 1
)

set "OUT=build\windows"
if not exist "%OUT%\obj" mkdir "%OUT%\obj"
set CXXFLAGS=/nologo /std:c++17 /O2 /EHsc /W3 /MT /utf-8 /permissive- /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS

rem The engine: every engine\*.cpp but the macOS files (obj\ holds only engine objects:
rem they all go into the library and the DLL).
set "SRC="
for %%f in (engine\*.cpp) do (
  if /i not "%%~nf"=="usb_macos" if /i not "%%~nf"=="awake_macos" set "SRC=!SRC! %%f"
)
echo Compiling the engine...
cl /c %CXXFLAGS% /DCS_BUILD_DLL /Fo"%OUT%\obj\\" %SRC%
if errorlevel 1 exit /b 1

lib /nologo /out:"%OUT%\coolscan.lib" "%OUT%\obj\*.obj"
if errorlevel 1 exit /b 1

echo Linking frameforty-engine.dll...
link /nologo /DLL /out:"%OUT%\frameforty-engine.dll" "%OUT%\obj\*.obj"
if errorlevel 1 exit /b 1

echo Building coolscan-native.exe...
cl %CXXFLAGS% /Fo"%OUT%\cli_main.obj" cli\main.cpp "%OUT%\coolscan.lib" /Fe"%OUT%\coolscan-native.exe" /link /nologo
if errorlevel 1 exit /b 1

echo Building engine-tests.exe...
cl %CXXFLAGS% /Fo"%OUT%\tests_main.obj" tests\tests.cpp "%OUT%\coolscan.lib" /Fe"%OUT%\engine-tests.exe" /link /nologo
if errorlevel 1 exit /b 1

if /i "%~1"=="test" (
  "%OUT%\engine-tests.exe"
  if errorlevel 1 exit /b 1
)

echo.
echo Built in native\%OUT%: frameforty-engine.dll, coolscan-native.exe, engine-tests.exe
exit /b 0
