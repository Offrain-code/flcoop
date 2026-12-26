@echo off
REM Build flcoop.exe (launcher) + flcoop_engine.dll (injected engine).
REM Requires MSVC Build Tools. Output goes to client\native\out\.
setlocal

set VCVARS="C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist %VCVARS% (
  echo vcvars64.bat not found - adjust VCVARS in build.bat
  exit /b 1
)
call %VCVARS% >nul

set ROOT=%~dp0
set OUT=%ROOT%out
if not exist "%OUT%" mkdir "%OUT%"

echo === compiling engine resource ===
rc /nologo /fo "%OUT%\flim_engine.res" "%ROOT%engine\flim_engine.rc"
if errorlevel 1 exit /b 1

echo === compiling Dear ImGui + HUD C++ ===
set IMGUI=%ROOT%third_party\imgui
cl /nologo /O2 /W3 /EHsc /c /I"%IMGUI%" "%IMGUI%\imgui.cpp" "%IMGUI%\imgui_draw.cpp" "%IMGUI%\imgui_tables.cpp" "%IMGUI%\imgui_widgets.cpp" "%IMGUI%\imgui_impl_win32.cpp" "%IMGUI%\imgui_impl_dx11.cpp" "%ROOT%engine\flim_imgui.cpp" /Fo"%OUT%\\"
if errorlevel 1 exit /b 1

echo === compiling engine DLL ===
cl /nologo /O2 /W3 /LD "%ROOT%engine\flim_engine.c" "%OUT%\flim_imgui.obj" "%OUT%\imgui.obj" "%OUT%\imgui_draw.obj" "%OUT%\imgui_tables.obj" "%OUT%\imgui_widgets.obj" "%OUT%\imgui_impl_win32.obj" "%OUT%\imgui_impl_dx11.obj" "%OUT%\flim_engine.res" /Fe:"%OUT%\flcoop_engine.dll" /Fo:"%OUT%\\" winhttp.lib d3d11.lib dxgi.lib
if errorlevel 1 exit /b 1

echo === compiling launcher resource ===
rc /nologo /fo "%OUT%\flim.res" "%ROOT%launcher\flim.rc"
if errorlevel 1 exit /b 1

echo === compiling launcher exe ===
cl /nologo /O2 /W3 "%ROOT%launcher\flim.c" "%OUT%\flim.res" /Fe:"%OUT%\flcoop.exe" /Fo:"%OUT%\\" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED user32.lib gdi32.lib winhttp.lib
if errorlevel 1 exit /b 1

echo === done ===
dir /b "%OUT%"
endlocal
