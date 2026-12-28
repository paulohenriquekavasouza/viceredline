@echo off
rem ViceRedline - builds build\ViceRedline.asi with MSVC (Visual Studio 2022+ or Build Tools,
rem workload "Desktop development with C++"). The ViceHook SDK is in sdk\vicehook.
setlocal EnableExtensions
cd /d "%~dp0"
echo %CMDCMDLINE% | findstr /I /C:"/c " >nul && set "PAUSE_AT_END=1"
set "SDK=%~dp0sdk\vicehook"

where cl >nul 2>&1
if not errorlevel 1 goto have_cl
set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_vswhere
setlocal EnableDelayedExpansion
for /f "usebackq delims=" %%I in (`""!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath"`) do if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
endlocal & set "VCVARS=%VCVARS%"
:no_vswhere
if not defined VCVARS (
  echo Visual Studio C++ compiler not found.
  goto fail
)
call "%VCVARS%" >nul
:have_cl

if not exist build mkdir build
lib /nologo /machine:x64 /def:"%SDK%\ViceHook.def" /out:build\ViceHook.lib >nul
if errorlevel 1 goto fail

echo Building ViceRedline.asi...
cl /nologo /std:c++17 /O2 /EHsc /MT /LD /utf-8 /W3 /D_CRT_SECURE_NO_WARNINGS /I"%SDK%\inc" /Fobuild\ src\*.cpp /link /LIBPATH:build ViceHook.lib user32.lib /OUT:build\ViceRedline.asi
if errorlevel 1 goto fail
echo.
echo Done: build\ViceRedline.asi. Copy it to the mods folder, next to ViceHook.dll.
goto done

:fail
echo.
echo Build failed.
set "BUILD_FAILED=1"
:done
if defined PAUSE_AT_END pause
if defined BUILD_FAILED exit /b 1
exit /b 0
