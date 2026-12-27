@echo off
setlocal
cd /d "%~dp0"

where cl >nul 2>nul
if not errorlevel 1 goto have_cl

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
if exist "%VSWHERE%" (
  for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
)
if not defined VSDIR (
  for /d %%v in ("%ProgramFiles%\Microsoft Visual Studio\*") do for /d %%e in ("%%v\*") do if exist "%%e\VC\Auxiliary\Build\vcvarsall.bat" set "VSDIR=%%e"
)
if not defined VSDIR (
  echo Visual Studio installation not found.
  exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul
if errorlevel 1 exit /b 1

:have_cl
if not exist build mkdir build
if not exist bin mkdir bin
del /q build\*.obj 2>nul

cl /nologo /c /O1 /Os /GS- /GR- /EHs-c- /Zc:threadSafeInit- /W4 /std:c++17 /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX src\*.cpp /Fo:build\
if errorlevel 1 exit /b 1

link /nologo /SUBSYSTEM:WINDOWS /ENTRY:Entry /NODEFAULTLIB /OPT:REF /OPT:ICF /MANIFEST:NO /Brepro /EMITTOOLVERSIONINFO:NO build\*.obj kernel32.lib user32.lib gdi32.lib shell32.lib advapi32.lib dxva2.lib dwmapi.lib shcore.lib ole32.lib oleaut32.lib wbemuuid.lib /OUT:bin\StarLight.exe
if errorlevel 1 exit /b 1

endlocal
