@echo off
setlocal EnableExtensions DisableDelayedExpansion
if "%~1"=="" goto :usage
set "BENCH_LABEL=%~1"
rem The label becomes part of a filename passed to DEL. Never accept paths or wildcards.
set BENCH_LABEL|"%SystemRoot%\System32\findstr.exe" /i /r /x /c:"BENCH_LABEL=[a-z0-9 ._-][a-z0-9 ._-]*" >nul || goto :usage
set "exe=%~f2"
pushd "%~dp0.." || exit /b 1
if not defined exe set "exe=build\msvc-release\Prim32Demo.exe"
if not exist "%exe%" (
    echo Missing executable: "%exe%" 1>&2
    goto :failed
)
if not exist build\ mkdir build || goto :failed
set "dump=build\bench_%BENCH_LABEL%.txt"
if exist "%dump%\." goto :failed
set "BENCH_FILTER=%~3"
rem A filtered run adds to the existing dump; a full run starts a fresh one.
if not defined BENCH_FILTER if exist "%dump%" del /q "%dump%"
if not defined BENCH_FILTER if exist "%dump%" goto :failed

call :run ui-default     "--mode 1 --count-exp 60" || goto :failed
call :run overdraw       "--mode 5 --count-exp 15" || goto :failed
call :run shadows        "--mode 6 --count-exp 40" || goto :failed
call :run cache-1M       "--mode 1 --count-exp 90 --cache-stress" || goto :failed
call :run cache-1M-raster "--mode 1 --count-exp 90 --cache-stress --cache-raster" || goto :failed
call :run text           "--mode 8 --count-exp 60" || goto :failed
call :run static-small   "--mode 0 --count-exp 0 --no-animate" || goto :failed
call :run idle-on-demand "--mode 0 --count-exp 0 --no-animate --on-demand --no-profiler" || goto :failed
call :run panels         "--mode 9 --bare --pixel-stats" || goto :failed
call :run panels-opaque  "--mode 9 --bare --pixel-stats --opaque-windows" || goto :failed
call :run charts         "--mode 10 --bare --pixel-stats" || goto :failed
call :run stacked        "--mode 11 --bare --pixel-stats" || goto :failed
call :run stacked-opaque "--mode 11 --bare --pixel-stats --opaque-windows" || goto :failed
call :run static-panels  "--mode 12 --bare --pixel-stats --no-animate" || goto :failed
call :run min-images     "--mode 13 --bare --pixel-stats" || goto :failed
call :run long-lists     "--mode 14 --bare --pixel-stats" || goto :failed
popd
exit /b 0

:run
if defined BENCH_FILTER (echo %~1| "%SystemRoot%\System32\findstr.exe" /i /c:"%BENCH_FILTER%" >nul || exit /b 0)
"%exe%" --label "%BENCH_LABEL%-%~1" --dump "%dump%" --append --warmup 5 --exit-after 6 %~2
exit /b %errorlevel%

:failed
popd
exit /b 1

:usage
echo Usage: %~nx0 ^<label^> [exe] [scenario-name-filter] 1>&2
echo Labels may contain letters, digits, spaces, dots, underscores and hyphens. 1>&2
exit /b 2
