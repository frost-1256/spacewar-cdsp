@echo off
rem Builds and test-signs ARM64 Release libcdsprpc.dll (KERNEL32.dll-only imports) and epicdspctl.exe.
rem Output: build\libcdsprpc.dll, build\libcdsprpc.lib, build\epicdspctl.exe.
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
set "OUT=%ROOT%\build"
set "OBJ=%OUT%\obj\userspace"
if not exist "%OBJ%" mkdir "%OBJ%"

echo [1/4] compile and link libcdsprpc.dll (ARM64 Release)
"%BIN%\cl.exe" /nologo /c /W4 /WX /O2 /GS /guard:cf /Gy /Zi /utf-8 /std:c++17 /permissive- /external:W0 /MT /D_WIN32_WINNT=0x0A00 ^
 /external:I "%VC%\include" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%KIT%\Include\%VER%\shared" ^
 /external:I "%KIT%\Include\%VER%\um" /Fo"%OBJ%\\" /Fd"%OBJ%\libcdsprpc.pdb" "%SRC%libcdsprpc.cxx" || exit /b 1
"%BIN%\link.exe" /NOLOGO /WX /DLL /MACHINE:ARM64 /SUBSYSTEM:WINDOWS /INCREMENTAL:NO /OPT:REF /OPT:ICF /GUARD:CF /DYNAMICBASE /NXCOMPAT /DEBUG ^
 /DEF:"%SRC%libcdsprpc.def" /PDB:"%OUT%\libcdsprpc.pdb" /OUT:"%OUT%\libcdsprpc.dll" /IMPLIB:"%OUT%\libcdsprpc.lib" ^
 /LIBPATH:"%VC%\lib\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" ^
 "%OBJ%\libcdsprpc.obj" kernel32.lib || exit /b 1

echo [2/4] verify inbox-only KERNEL32.dll imports on libcdsprpc.dll
"%BIN%\dumpbin.exe" /nologo /IMPORTS "%OUT%\libcdsprpc.dll" > "%OBJ%\libcdsprpc_imports.txt" || exit /b 1
python -c "import re,sys; txt=open(sys.argv[1]).read(); dlls=re.findall(r'^\s+([A-Za-z0-9_.-]+\.dll)\s*$',txt,re.M); print('libcdsprpc.dll imports:', dlls); sys.exit(0 if dlls==['KERNEL32.dll'] else 1)" "%OBJ%\libcdsprpc_imports.txt" || exit /b 1

echo [3/4] compile and link epicdspctl.exe (ARM64 Release)
"%BIN%\cl.exe" /nologo /c /W4 /WX /O2 /GS /guard:cf /Gy /Zi /utf-8 /std:c++17 /permissive- /external:W0 /MT /D_WIN32_WINNT=0x0A00 ^
 /external:I "%VC%\include" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%KIT%\Include\%VER%\shared" ^
 /external:I "%KIT%\Include\%VER%\um" /Fo"%OBJ%\\" /Fd"%OBJ%\epicdspctl.pdb" "%SRC%epicdspctl.cpp" || exit /b 1
"%BIN%\link.exe" /NOLOGO /WX /MACHINE:ARM64 /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /OPT:REF /OPT:ICF /GUARD:CF /DYNAMICBASE /NXCOMPAT /DEBUG ^
 /PDB:"%OUT%\epicdspctl.pdb" /OUT:"%OUT%\epicdspctl.exe" ^
 /LIBPATH:"%VC%\lib\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" ^
 "%OBJ%\epicdspctl.obj" kernel32.lib || exit /b 1

echo [4/4] test-sign libcdsprpc.dll and epicdspctl.exe
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%OUT%\libcdsprpc.dll" || exit /b 1
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%OUT%\epicdspctl.exe" || exit /b 1
echo BUILD_OK
