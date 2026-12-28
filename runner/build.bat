@echo off
setlocal
cd /d "%~dp0.."

call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
  echo [ERROR] Failed to initialize MSVC x64 environment.
  exit /b 1
)

echo [1/3] Building reconcile_test.exe...
cl /nologo /std:c++17 /O2 /EHsc /W4 ^
  core\LiveTrades\engine\engine.cpp ^
  core\LiveTrades\engine\query_service.cpp ^
  core\LiveTrades\archive\clickhouse_writer.cpp ^
  core\LiveTrades\tests\reconcile_test.cpp ^
  /Fe:core\LiveTrades\tests\reconcile_test.exe /Fo:core\LiveTrades\tests\
if errorlevel 1 exit /b 1

echo [2/3] Building bench_new_ring.exe...
cl /nologo /std:c++17 /O2 /EHsc /W4 /D_CRT_SECURE_NO_WARNINGS ^
  core\LiveTrades\engine\engine.cpp ^
  core\LiveTrades\engine\query_service.cpp ^
  core\LiveTrades\tests\bench_new_ring.cpp ^
  /Fe:core\LiveTrades\tests\bench_new_ring.exe /Fo:core\LiveTrades\tests\
if errorlevel 1 exit /b 1

echo [3/3] Building sql_poller_test.exe...
cl /nologo /std:c++17 /O2 /EHsc /W4 /D_CRT_SECURE_NO_WARNINGS ^
  core\LiveTrades\engine\engine.cpp ^
  core\LiveTrades\engine\query_service.cpp ^
  core\LiveTrades\ingest\sql_poller.cpp ^
  core\LiveTrades\tests\sql_poller_test.cpp ^
  odbc32.lib ^
  /Fe:core\LiveTrades\tests\sql_poller_test.exe /Fo:core\LiveTrades\tests\
if errorlevel 1 exit /b 1

echo [OK] All targets built.