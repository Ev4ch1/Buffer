@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
  echo Visual Studio C++ Build Tools not found.
  exit /b 1
)
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
rem The exe's icon: the TON 618 logo (src\ton618.h), rendered into assets\ton618.ico by a small build-time tool.
if not exist assets\ton618.ico (
  if not exist assets mkdir assets
  cl /nologo /std:c++20 /O2 /EHsc /W3 /MT /DUNICODE /D_UNICODE /Fobuild\ /Fe:build\make_ton618_icon.exe tools\make_ton618_icon.cpp /link /SUBSYSTEM:CONSOLE >nul || exit /b 1
  build\make_ton618_icon.exe assets\ton618.ico assets\ton618.png 512 || exit /b 1
)
rc /nologo /fo build\app.res src\app.rc || exit /b 1
rem Webcam overlay shader, compiled to bytecode headers (embedded in the exe, nothing compiled at runtime).
fxc /nologo /T vs_5_0 /E vsmain /O3 /Vn g_overlayVS /Fh build\overlay_vs.h src\overlay.hlsl >nul || exit /b 1
fxc /nologo /T ps_5_0 /E psmain /O3 /Vn g_overlayPS /Fh build\overlay_ps.h src\overlay.hlsl >nul || exit /b 1
rem Size vs speed: the capture / encode / mux hot paths are optimised for speed (/O2); everything else (UI, settings,
rem sharing, AI glue) for size (/O1 /Gw). Together that keeps the static, single-file exe under 1 MB.
rem Optional: %1 = output path (default Buffer.exe), %2 = extra compiler flags.
set "OUT=%~1"
if not defined OUT set "OUT=Buffer.exe"
if not exist build\obj mkdir build\obj
del /q build\obj\*.obj 2>nul
set "FAST=src\audio.cpp src\video.cpp src\mp4.cpp src\remux.cpp src\webcam.cpp"
set "SMALL="
for %%f in (src\*.cpp) do (
  set "hot="
  for %%h in (%FAST%) do if /i "%%f"=="%%h" set "hot=1"
  if not defined hot set "SMALL=!SMALL! %%f"
)
set "CF=/nologo /c /std:c++20 /EHsc /W3 /MT /DUNICODE /D_UNICODE /Ibuild /Fobuild\obj\ %~2"
cl %CF% /O2 %FAST% || exit /b 1
cl %CF% /O1 /Gw !SMALL! || exit /b 1
link /nologo /OUT:"%OUT%" build\obj\*.obj build\app.res /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\app.manifest /OPT:REF /OPT:ICF ^
   d3d11.lib dxgi.lib mfplat.lib mf.lib mfreadwrite.lib mfuuid.lib wmcodecdspuuid.lib comctl32.lib gdi32.lib ole32.lib oleaut32.lib avrt.lib winmm.lib user32.lib shell32.lib dwmapi.lib uxtheme.lib gdiplus.lib comdlg32.lib shlwapi.lib shcore.lib mfplay.lib windowscodecs.lib advapi32.lib d2d1.lib dwrite.lib crypt32.lib winhttp.lib
if errorlevel 1 exit /b 1
echo.
echo Built %OUT%
