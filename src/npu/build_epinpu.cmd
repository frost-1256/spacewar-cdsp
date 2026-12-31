@echo off
rem Builds and test-signs the ARM64 MCDM NPU package: EpiNpu.sys, epinpu_umd.dll, EpiNpu.inf, epinpu.cat, epinpudemo.exe.
rem Output: build\npu. Set EWDK to the EWDK drive if not H:.
setlocal
if not defined EWDK set "EWDK=H:"
set "KIT=%EWDK%\Program Files\Windows Kits\10"
set "VER=10.0.28000.0"
if not defined CERT (
  for /f "usebackq delims=" %%C in (`powershell -NoProfile -Command "$s=New-Object System.Security.Cryptography.X509Certificates.X509Store('My','CurrentUser');$s.Open('ReadOnly');$c=$s.Certificates|Where-Object{$_.HasPrivateKey -and $_.Subject -notlike '*localhost*'}|Select-Object -First 1;if(-not $c){$c=$s.Certificates|Where-Object{$_.HasPrivateKey}|Select-Object -First 1};if($c){$c.Thumbprint};$s.Close()"`) do set "CERT=%%C"
)
if not defined CERT (
  echo No test-signing certificate with private key found in CurrentUser\My ^(or set CERT^).
  exit /b 1
)
set "VC="
for /d %%D in ("%EWDK%\Program Files\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\*") do set "VC=%%D"
if not defined VC (
  echo MSVC not found on %EWDK%
  exit /b 1
)
set "CL=" & set "_CL_=" & set "LINK=" & set "_LINK_=" & set "INCLUDE=" & set "LIB="
set "BIN=%VC%\bin\Hostx64\arm64"
set "PATH=%VC%\bin\Hostx64\x64;%PATH%"
set "SIGNTOOL=%KIT%\bin\%VER%\x64\signtool.exe"
set "SRC=%~dp0"
for %%D in ("%~dp0..\..") do set "ROOT=%%~fD"
set "OUT=%ROOT%\build\npu"
set "OBJ=%ROOT%\build\obj\npu"
set "PKG=%OBJ%\package"
if not exist "%OUT%" mkdir "%OUT%"
if not exist "%PKG%" mkdir "%PKG%"
del /q "%PKG%\*" "%OUT%\EpiNpu.sys" "%OUT%\epinpu_umd.dll" "%OUT%\EpiNpu.inf" "%OUT%\epinpu.cat" "%OUT%\epinpudemo.exe" >nul 2>&1

set "KMFLAGS=/nologo /c /W4 /WX /O2 /GS /Gy /Zi /utf-8 /std:c++17 /permissive- /external:W0 /D_ARM64_ /DARM64 /D_WIN64 /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /DNTDDI_VERSION=0x0A00000C"
set "UMFLAGS=/nologo /c /W4 /O2 /GS /Gy /Zi /MT /EHsc /utf-8 /std:c++17 /external:W0 /D_ARM64_ /DARM64 /D_WIN64 /DUNICODE /D_UNICODE /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00"

echo [1/6] compile and link epinpu_umd.dll (ARM64 Release)
"%BIN%\cl.exe" %UMFLAGS% ^
 /external:I "%KIT%\Include\%VER%\um" /external:I "%KIT%\Include\%VER%\shared" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%VC%\include" ^
 /Fo"%OBJ%\epinpu_umd.obj" /Fd"%OBJ%\umd.pdb" "%SRC%epinpu_umd.cxx" || exit /b 1
"%BIN%\link.exe" /NOLOGO /DLL /MACHINE:ARM64 /OPT:REF /OPT:ICF /DYNAMICBASE /NXCOMPAT /RELEASE /DEBUG ^
 /DEF:"%SRC%epinpu_umd.def" /OUT:"%PKG%\epinpu_umd.dll" /IMPLIB:"%OBJ%\epinpu_umd.lib" /PDB:"%OUT%\epinpu_umd.pdb" ^
 /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%VC%\lib\arm64" ^
 "%OBJ%\epinpu_umd.obj" kernel32.lib || exit /b 1

echo [2/6] compile and link EpiNpu.sys (ARM64 Release, MCDM WDDM 2.6)
"%BIN%\cl.exe" %KMFLAGS% /kernel /Zc:threadSafeInit- /forceInterlockedFunctions- /DPOOL_ZERO_DOWN_LEVEL_SUPPORT=0 ^
 /external:I "%KIT%\Include\%VER%\km" /external:I "%KIT%\Include\%VER%\km\crt" /external:I "%KIT%\Include\%VER%\shared" /external:I "%VC%\include" ^
 /Fo"%OBJ%\epinpu.obj" /Fd"%OBJ%\epinpu.pdb" "%SRC%epinpu.cxx" || exit /b 1
"%BIN%\link.exe" /NOLOGO /WX /MACHINE:ARM64 /DRIVER /SUBSYSTEM:NATIVE,10.00 /VERSION:10.0 /OSVERSION:10.0 /ENTRY:DriverEntry ^
 /INTEGRITYCHECK /NODEFAULTLIB /INCREMENTAL:NO /OPT:REF /OPT:ICF /DYNAMICBASE /NXCOMPAT /RELEASE /DEBUG ^
 /PDB:"%OUT%\EpiNpu.pdb" /OUT:"%PKG%\EpiNpu.sys" "%OBJ%\epinpu.obj" /LIBPATH:"%KIT%\Lib\%VER%\km\arm64" ^
 displib.lib ntoskrnl.lib hal.lib "%KIT%\Lib\%VER%\um\arm64\arm64rt.lib" BufferOverflowFastFailK.lib || exit /b 1

echo [3/6] verify zero floating-point instructions in EpiNpu.sys
"%BIN%\dumpbin.exe" /nologo /disasm:nobytes "%PKG%\EpiNpu.sys" > "%OBJ%\EpiNpu.asm" || exit /b 1
python "%ROOT%\tests\check_no_fp.py" "%OBJ%\EpiNpu.asm" || exit /b 1
if exist "C:\Program Files\LLVM\bin\llvm-objdump.exe" (
  "C:\Program Files\LLVM\bin\llvm-objdump.exe" -d "%OBJ%\epinpu.obj" > "%OBJ%\EpiNpu_llvm.asm" || exit /b 1
  python "%ROOT%\tests\check_no_fp.py" --llvm "%OBJ%\EpiNpu_llvm.asm" || exit /b 1
)

echo [4/6] compile and link epinpudemo.exe (ARM64 Release)
"%BIN%\cl.exe" %UMFLAGS% ^
 /external:I "%KIT%\Include\%VER%\um" /external:I "%KIT%\Include\%VER%\shared" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%VC%\include" ^
 /Fo"%OBJ%\epinpudemo.obj" /Fd"%OBJ%\demo.pdb" "%SRC%epinpudemo.cpp" || exit /b 1
"%BIN%\link.exe" /NOLOGO /SUBSYSTEM:CONSOLE /MACHINE:ARM64 /OPT:REF /OPT:ICF /DYNAMICBASE /NXCOMPAT /RELEASE /DEBUG ^
 /OUT:"%OUT%\epinpudemo.exe" /PDB:"%OUT%\epinpudemo.pdb" ^
 /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%VC%\lib\arm64" ^
 "%OBJ%\epinpudemo.obj" kernel32.lib gdi32.lib ole32.lib || exit /b 1

echo [5/6] sign binaries and verify EpiNpu.inf
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%PKG%\EpiNpu.sys" || exit /b 1
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%PKG%\epinpu_umd.dll" || exit /b 1
copy /y "%SRC%EpiNpu.inf" "%PKG%\EpiNpu.inf" >nul || exit /b 1
"%KIT%\Tools\%VER%\x64\infverif.exe" /w /v "%PKG%\EpiNpu.inf" || exit /b 1

echo [6/6] generate and sign epinpu.cat
"%KIT%\bin\%VER%\x86\inf2cat.exe" /driver:"%PKG%" /os:10_CO_ARM64,10_NI_ARM64,10_GE_ARM64 /uselocaltime || exit /b 1
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%PKG%\epinpu.cat" || exit /b 1

copy /y "%PKG%\*" "%OUT%\" >nul || exit /b 1
echo EPINPU_BUILD_OK
