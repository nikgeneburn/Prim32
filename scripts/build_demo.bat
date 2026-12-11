@echo off
rem Prim32 demo build. Finds MSVC via vswhere when not already on PATH.
setlocal EnableExtensions

set "ROOT=%~dp0.."
for %%I in ("%ROOT%") do set "ROOT=%%~fI"
set "OUT=%ROOT%\build\msvc-release"
set "OBJ=%OUT%\obj"

rem Resolve vswhere path outside any parenthesized block (x86 path has parens).
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"

where cl >nul 2>nul
if not errorlevel 1 goto :have_cl

if not exist "%VSWHERE%" (
    echo ERROR: cl.exe not found and vswhere.exe is missing.
    echo Install Visual Studio with C++ tools, or open an x64 Native Tools prompt.
    exit /b 1
)

set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
    echo ERROR: No Visual Studio install with VC tools was found.
    exit /b 1
)
if not exist "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" (
    echo ERROR: vcvars64.bat not found under "%VSINSTALL%"
    exit /b 1
)
echo Using Visual Studio tools from:
echo   %VSINSTALL%
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>nul
if errorlevel 1 (
    echo ERROR: cl.exe still not available after vcvars64.
    exit /b 1
)

:have_cl
if not exist "%OBJ%" mkdir "%OBJ%"

rem Recompiles the shader bytecode header only when the HLSL changed.
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\scripts\build_shaders.ps1"
if errorlevel 1 exit /b 1

rem /utf-8: the sources are UTF-8. Without it MSVC reads them as CP1252, which
rem mangles wide literals (the window title's em dash became "a??"). Narrow
rem literals stay UTF-8 bytes either way, which is what Prim32's text API wants.
cl /nologo /std:c++17 /O2 /Oi /Ot /GL /fp:fast /utf-8 /EHs-c- /GR- /DNDEBUG /DUNICODE /D_UNICODE ^
   /I"%ROOT%\include" ^
   /I"%ROOT%\src" ^
   "%ROOT%\src\prim32.cpp" ^
   "%ROOT%\src\prim32_state.cpp" ^
   "%ROOT%\src\prim32_resources.cpp" ^
   "%ROOT%\src\prim32_freetype.cpp" ^
   "%ROOT%\src\backends\prim32_dx12.cpp" ^
   "%ROOT%\src\profiler\p32prof.cpp" ^
   "%ROOT%\src\profiler\p32prof_ui.cpp" ^
   "%ROOT%\examples\d3d12_demo\main.cpp" ^
   /Fo"%OBJ%\\" /Fe"%OUT%\Prim32Demo.exe" ^
   /link /LTCG /SUBSYSTEM:WINDOWS d3d12.lib dxgi.lib user32.lib gdi32.lib psapi.lib ole32.lib windowscodecs.lib shell32.lib

set "RESULT=%ERRORLEVEL%"
if "%RESULT%"=="0" (
    echo.
    echo   OK -^> %OUT%\Prim32Demo.exe
)

endlocal & exit /b %RESULT%
