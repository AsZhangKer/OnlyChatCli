@echo off
rem Build the 1.21.11 rust backend.
rem
rem Why this script exists: building bridge-rust-12111 needs two special things
rem that are easy to forget.
rem
rem   1) nightly toolchain - simdnbt uses #![feature(portable_simd)]
rem   2) RUSTFLAGS=-Znext-solver=no - the current nightly's new trait solver
rem      rejects azalea 0.15.1's const-generic code with E0284
rem      ("cannot satisfy FixedBitSet<N>::{constant#0} == _").
rem
rem Build takes about 9-11 minutes because of LTO + codegen-units=1.
rem
rem Usage:
rem   tools\build-rust-12111.bat

setlocal
cd /d "%~dp0..\bridge-rust-12111"

set "RUSTFLAGS=-Znext-solver=no"

echo [BUILD] 1.21.11 rust backend (nightly, next-solver off) ...
cargo +nightly build --release
if errorlevel 1 (
    echo.
    echo [FAILED] see the cargo output above
    exit /b 1
)

copy /y "target\release\mistcraft-bridge.exe" "..\bridge\mistcraft-bridge-12111.exe" >nul
if errorlevel 1 (
    echo [ERROR] cannot copy to ..\bridge\mistcraft-bridge-12111.exe
    exit /b 1
)

echo.
echo [OK] bridge\mistcraft-bridge-12111.exe
for %%F in ("..\bridge\mistcraft-bridge-12111.exe") do echo      size: %%~zF bytes
endlocal
