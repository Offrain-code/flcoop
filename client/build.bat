@echo off
REM Build flcoop.exe (launcher) + flcoop_engine.dll (injected engine).
REM Requires MSVC Build Tools (or Visual Studio C++ workload) and Python 3.
REM Output goes to client\out\.
setlocal

if not defined VSCMD_VER (
  call :setup_msvc
  if errorlevel 1 exit /b 1
)

set "ROOT=%~dp0"
set "OUT=%ROOT%out"
if not exist "%OUT%" mkdir "%OUT%"

set "GEN_SCRIPT=%ROOT%scripts\gen_midi_script.py"
echo === generating official MIDI bridge header ===
where py >nul 2>&1
if not errorlevel 1 (
  py -3 -B "%GEN_SCRIPT%"
  if errorlevel 1 exit /b 1
) else (
  where python >nul 2>&1
  if errorlevel 1 (
    echo ERROR: Python 3 is required to generate client\out\flim_midi_script_gen.h
    exit /b 1
  )
  python -B "%GEN_SCRIPT%"
  if errorlevel 1 exit /b 1
)

echo === compiling engine resource ===
rc /nologo /fo "%OUT%\flim_engine.res" "%ROOT%engine\flim_engine.rc"
if errorlevel 1 exit /b 1

echo === compiling Dear ImGui + HUD C++ ===
set "IMGUI=%ROOT%third_party\imgui"
cl /nologo /O2 /W3 /utf-8 /EHsc /c /I"%IMGUI%" "%IMGUI%\imgui.cpp" "%IMGUI%\imgui_draw.cpp" "%IMGUI%\imgui_tables.cpp" "%IMGUI%\imgui_widgets.cpp" "%IMGUI%\imgui_impl_win32.cpp" "%IMGUI%\imgui_impl_dx11.cpp" "%ROOT%engine\flim_imgui.cpp" /Fo"%OUT%\\"
if errorlevel 1 exit /b 1

echo === compiling engine DLL ===
cl /nologo /O2 /W3 /utf-8 /LD /I"%OUT%" "%ROOT%engine\flim_engine.c" "%ROOT%engine\flim_local_host.c" "%ROOT%engine\flim_midi_bridge.c" "%ROOT%engine\flim_net_ws.c" "%OUT%\flim_imgui.obj" "%OUT%\imgui.obj" "%OUT%\imgui_draw.obj" "%OUT%\imgui_tables.obj" "%OUT%\imgui_widgets.obj" "%OUT%\imgui_impl_win32.obj" "%OUT%\imgui_impl_dx11.obj" "%OUT%\flim_engine.res" /Fe:"%OUT%\flcoop_engine.dll" /Fo:"%OUT%\\" winhttp.lib d3d11.lib dxgi.lib winmm.lib ole32.lib ws2_32.lib bcrypt.lib wintrust.lib crypt32.lib shell32.lib advapi32.lib
if errorlevel 1 exit /b 1

echo === compiling launcher resource ===
rc /nologo /fo "%OUT%\flim.res" "%ROOT%launcher\flim.rc"
if errorlevel 1 exit /b 1

echo === compiling launcher exe ===
cl /nologo /O2 /W3 /utf-8 /I"%OUT%" "%ROOT%launcher\flim.c" "%ROOT%launcher\flim_updater.c" "%ROOT%launcher\flim_midi_setup.c" "%OUT%\flim.res" /Fe:"%OUT%\flcoop.exe" /Fo:"%OUT%\\" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED user32.lib gdi32.lib winhttp.lib bcrypt.lib shell32.lib advapi32.lib ole32.lib uuid.lib version.lib crypt32.lib
if errorlevel 1 exit /b 1

echo === done ===
dir /b "%OUT%\flcoop.exe" "%OUT%\flcoop_engine.dll" 2>nul
endlocal
exit /b 0

:setup_msvc
set "VCVARS="
if defined VSINSTALLDIR if exist "%VSINSTALLDIR%VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%VSINSTALLDIR%VC\Auxiliary\Build\vcvars64.bat"
if defined VCVARS goto :have_vs
set "VS_INST=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
if not exist "%VS_INST%\vswhere.exe" goto :try_default_vs
pushd "%VS_INST%"
for /f "usebackq tokens=*" %%i in (`vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
  if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
)
popd
if defined VCVARS goto :have_vs
:try_default_vs
if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS (
  echo vcvars64.bat not found - install Visual Studio C++ Build Tools or set VSINSTALLDIR
  exit /b 1
)
:have_vs
call "%VCVARS%" >nul
exit /b 0
