@echo off
rem Builds and runs x64 AddressSanitizer host unit tests (cdsp_test.exe, soc_profile_test.exe, cdsprpc_test.exe). Never touches any phone.
setlocal
if not defined EWDK set "EWDK=H:"
call "%EWDK%\BuildEnv\SetupBuildEnv.cmd" amd64 >nul 2>&1
@echo off
set "KIT=%EWDK%\Program Files\Windows Kits\10"
set "INCLUDE=%INCLUDE%;%KIT%\Include\10.0.28000.0\ucrt;%KIT%\Include\10.0.28000.0\um;%KIT%\Include\10.0.28000.0\shared"
set "LIB=%LIB%;%KIT%\Lib\10.0.28000.0\ucrt\x64;%KIT%\Lib\10.0.28000.0\um\x64"
for %%D in ("%~dp0..") do set "ROOT=%%~fD"
set "OUT=%ROOT%\build\test\cdsp_test"
if not exist "%OUT%" mkdir "%OUT%"

echo === cdsp_test (x64 ASan) ===
cl /nologo /EHsc /W4 /WX /O2 /Zi /std:c++17 /permissive- /utf-8 /MT /fsanitize=address ^
 /Fo"%OUT%\\" /Fd"%OUT%\\" /Fe"%OUT%\cdsp_test.exe" "%ROOT%\tests\cdsp_test.cxx" /link /INCREMENTAL:NO || exit /b 1
"%OUT%\cdsp_test.exe" || exit /b 1

set "POUT=%ROOT%\build\test\soc_profile_test"
if not exist "%POUT%" mkdir "%POUT%"
echo === soc_profile_test (x64 ASan) ===
cl /nologo /EHsc /W4 /WX /O2 /Zi /std:c++17 /permissive- /utf-8 /MT /fsanitize=address ^
 /Fo"%POUT%\\" /Fd"%POUT%\\" /Fe"%POUT%\soc_profile_test.exe" "%ROOT%\tests\soc_profile_test.cxx" /link /INCREMENTAL:NO || exit /b 1
"%POUT%\soc_profile_test.exe" || exit /b 1

set "ROUT=%ROOT%\build\test\cdsprpc_test"
if not exist "%ROUT%" mkdir "%ROUT%"
echo === cdsprpc_test (x64 ASan) ===
cl /nologo /EHsc /W4 /WX /O2 /Zi /std:c++17 /permissive- /utf-8 /MT /fsanitize=address ^
 /Fo"%ROUT%\\" /Fd"%ROUT%\\" /Fe"%ROUT%\cdsprpc_test.exe" "%ROOT%\tests\cdsprpc_test.cxx" /link /INCREMENTAL:NO || exit /b 1
"%ROUT%\cdsprpc_test.exe" || exit /b 1
echo HOST_TESTS_OK
