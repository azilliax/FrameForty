@echo off
rem SPDX-License-Identifier: GPL-2.0-only
rem Builds FrameForty for Windows (x64) with Microsoft's free Visual Studio Build Tools
rem (workload "Desktop development with C++"). Run it from any Command Prompt:
rem
rem   native\windows\build.cmd          build into native\build\windows (engine, CLI, tests, app)
rem   native\windows\build.cmd test     build, then run the engine tests
rem   native\windows\build.cmd installer   build, then the MSI (FrameForty-VERSION.msi)
rem   native\windows\build.cmd release     everything: build, the engine tests, then the MSI
rem   (release is the same as build.cmd test installer; on macOS: make -C native release)
rem
rem The app (native\windows\app, WPF) also needs the workload ".NET desktop build tools".
rem
rem The C++ runtime is linked in (/MT), so the programs need nothing installed on
rem Windows 10 or 11 (no Visual C++ Redistributable).
setlocal enabledelayedexpansion
cd /d "%~dp0\.."

rem Outside a Developer Command Prompt: find the Build Tools with vswhere and set up the
rem x64 compiler (vcvarsall).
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

rem The engine: every engine\*.cpp but the macOS and Linux files (obj\ holds only engine objects:
rem they all go into the library and the DLL).
set "SRC="
for %%f in (engine\*.cpp) do (
  set "NAME=%%~nf"
  if /i not "!NAME:~-6!"=="_macos" if /i not "!NAME:~-6!"=="_linux" set "SRC=!SRC! %%f"
)
rem CS_BUILD_DLL: export capi.h's functions from the DLL.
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

rem The app: WPF on .NET Framework 4.8 (workload ".NET desktop build tools"), into
rem build\windows\FrameForty with the engine DLL beside FrameForty.exe.
echo Building FrameForty.exe...
set "MSBUILD="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
  for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do set "MSBUILD=%%i"
)
if not defined MSBUILD (
  echo MSBuild not found: install ".NET desktop build tools" in the Visual Studio Installer to build the app.
  exit /b 1
)
"%MSBUILD%" windows\app\FrameForty.csproj /nologo /v:minimal /p:Configuration=Release /p:Platform=x64
if errorlevel 1 exit /b 1
copy /y "%OUT%\frameforty-engine.dll" "%OUT%\FrameForty\" >nul
if errorlevel 1 exit /b 1

rem What to do after the build: test, installer, or release (both).
set "RUNTESTS="
set "INSTALLER="
for %%a in (%*) do (
  if /i "%%~a"=="test" set "RUNTESTS=1"
  if /i "%%~a"=="installer" set "INSTALLER=1"
  if /i "%%~a"=="release" set "RUNTESTS=1" & set "INSTALLER=1"
)

if defined RUNTESTS (
  "%OUT%\engine-tests.exe"
  if errorlevel 1 exit /b 1
)

rem The MSI (WiX v5, fetched from NuGet by MSBuild on first use) into build\windows\installer.
if defined INSTALLER (
  echo Building the installer...
  "%MSBUILD%" windows\installer\FrameForty.wixproj -restore /nologo /v:minimal /p:Configuration=Release
  if errorlevel 1 exit /b 1
)

echo.
echo Built in native\%OUT%: frameforty-engine.dll, coolscan-native.exe, engine-tests.exe,
echo and the app in native\%OUT%\FrameForty (FrameForty.exe + frameforty-engine.dll)
if defined INSTALLER echo and the installer in native\%OUT%\installer
exit /b 0
