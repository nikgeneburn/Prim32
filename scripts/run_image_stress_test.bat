@echo off
setlocal EnableExtensions

set "ROOT=%~dp0.."
for %%I in ("%ROOT%") do set "ROOT=%%~fI"
set "IMAGE=C:\Program Files (x86)\Steam\steamapps\common\Rust\Bundles\items\clone.hemp.png"

if exist "%IMAGE%" goto :image_found
echo ERROR: Source image not found:
echo   %IMAGE%
exit /b 1

:image_found

call "%ROOT%\scripts\build_demo.bat"
if errorlevel 1 exit /b %ERRORLEVEL%

echo.
echo Starting 50-image full-quality sprite stress test uncapped...
"%ROOT%\build\msvc-release\Prim32Demo.exe" ^
    --image-test ^
    --image-path "%IMAGE%" ^
    %*

endlocal & exit /b %ERRORLEVEL%
