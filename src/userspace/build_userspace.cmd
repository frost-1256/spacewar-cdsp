@echo off
rem Builds and test-signs ARM64 Release libcdsprpc.dll (KERNEL32.dll-only imports), epicdspctl.exe, and epiqnnprobe.exe.
rem Output: build\libcdsprpc.dll, build\libcdsprpc.lib, build\epicdspctl.exe, build\epiqnnprobe.exe.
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

echo [1/5] compile and link libcdsprpc.dll (ARM64 Release)
"%BIN%\cl.exe" /nologo /c /W4 /WX /O2 /GS /guard:cf /Gy /Zi /utf-8 /std:c++17 /permissive- /external:W0 /MT /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A00000C ^
 /external:I "%VC%\include" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%KIT%\Include\%VER%\shared" ^
 /external:I "%KIT%\Include\%VER%\um" /Fo"%OBJ%\\" /Fd"%OBJ%\libcdsprpc.pdb" "%SRC%libcdsprpc.cxx" || exit /b 1
"%BIN%\link.exe" /NOLOGO /WX /DLL /MACHINE:ARM64 /SUBSYSTEM:WINDOWS /INCREMENTAL:NO /OPT:REF /OPT:ICF /GUARD:CF /DYNAMICBASE /NXCOMPAT /DEBUG ^
 /DEF:"%SRC%libcdsprpc.def" /PDB:"%OUT%\libcdsprpc.pdb" /OUT:"%OUT%\libcdsprpc.dll" /IMPLIB:"%OUT%\libcdsprpc.lib" ^
 /LIBPATH:"%VC%\lib\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" ^
 "%OBJ%\libcdsprpc.obj" kernel32.lib || exit /b 1

echo [2/5] verify inbox-only KERNEL32.dll imports and 27 exports on libcdsprpc.dll
"%BIN%\dumpbin.exe" /nologo /IMPORTS "%OUT%\libcdsprpc.dll" > "%OBJ%\libcdsprpc_imports.txt" || exit /b 1
python -c "import re,sys; txt=open(sys.argv[1]).read(); dlls=re.findall(r'^\s+([A-Za-z0-9_.-]+\.dll)\s*$',txt,re.M); print('libcdsprpc.dll imports:', dlls); sys.exit(0 if dlls==['KERNEL32.dll'] else 1)" "%OBJ%\libcdsprpc_imports.txt" || exit /b 1
"%BIN%\dumpbin.exe" /nologo /EXPORTS "%OUT%\libcdsprpc.dll" > "%OBJ%\libcdsprpc_exports.txt" || exit /b 1
python -c "import re,sys; txt=open(sys.argv[1]).read(); exp=re.findall(r'^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+([A-Za-z0-9_]+)(?:\s*=.*)?\s*$',txt,re.M); req=['remote_handle_open','remote_handle_invoke','remote_handle_close','remote_handle64_open','remote_handle64_invoke','remote_handle64_close','remote_handle_control','remote_handle64_control','remote_session_control','remote_mmap','remote_munmap','remote_mmap64','remote_munmap64','remote_register_buf','remote_register_buf_attr','remote_register_dma_handle','remote_register_dma_handle_attr','remote_register_fd','rpcmem_init','rpcmem_deinit','rpcmem_alloc','rpcmem_alloc2','rpcmem_free','rpcmem_to_fd','remote_set_mode','fastrpc_mmap','fastrpc_munmap']; miss=[s for s in req if s not in exp]; print(f'libcdsprpc.dll exports ({len(exp)}):', exp); print('missing:', miss); sys.exit(0 if not miss and len(exp)==len(req) else 1)" "%OBJ%\libcdsprpc_exports.txt" || exit /b 1

echo [3/5] compile and link epicdspctl.exe (ARM64 Release)
"%BIN%\cl.exe" /nologo /c /W4 /WX /O2 /GS /guard:cf /Gy /Zi /utf-8 /std:c++17 /permissive- /external:W0 /MT /D_WIN32_WINNT=0x0A00 ^
 /external:I "%VC%\include" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%KIT%\Include\%VER%\shared" ^
 /external:I "%KIT%\Include\%VER%\um" /Fo"%OBJ%\\" /Fd"%OBJ%\epicdspctl.pdb" "%SRC%epicdspctl.cpp" || exit /b 1
"%BIN%\link.exe" /NOLOGO /WX /MACHINE:ARM64 /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /OPT:REF /OPT:ICF /GUARD:CF /DYNAMICBASE /NXCOMPAT /DEBUG ^
 /PDB:"%OUT%\epicdspctl.pdb" /OUT:"%OUT%\epicdspctl.exe" ^
 /LIBPATH:"%VC%\lib\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" ^
 "%OBJ%\epicdspctl.obj" kernel32.lib || exit /b 1

echo [4/5] compile and link epiqnnprobe.exe (ARM64 Release)
"%BIN%\cl.exe" /nologo /c /W4 /WX /O2 /GS /guard:cf /Gy /Zi /utf-8 /std:c++17 /permissive- /external:W0 /MT /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A00000C ^
 /external:I "%VC%\include" /external:I "%KIT%\Include\%VER%\ucrt" /external:I "%KIT%\Include\%VER%\shared" ^
 /external:I "%KIT%\Include\%VER%\um" /Fo"%OBJ%\\" /Fd"%OBJ%\epiqnnprobe.pdb" "%SRC%epiqnnprobe.cpp" || exit /b 1
"%BIN%\link.exe" /NOLOGO /WX /MACHINE:ARM64 /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /OPT:REF /OPT:ICF /GUARD:CF /DYNAMICBASE /NXCOMPAT /DEBUG ^
 /PDB:"%OUT%\epiqnnprobe.pdb" /OUT:"%OUT%\epiqnnprobe.exe" ^
 /LIBPATH:"%VC%\lib\arm64" /LIBPATH:"%KIT%\Lib\%VER%\ucrt\arm64" /LIBPATH:"%KIT%\Lib\%VER%\um\arm64" ^
 "%OBJ%\epiqnnprobe.obj" kernel32.lib || exit /b 1

echo [5/5] test-sign libcdsprpc.dll, epicdspctl.exe, and epiqnnprobe.exe
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%OUT%\libcdsprpc.dll" || exit /b 1
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%OUT%\epicdspctl.exe" || exit /b 1
"%SIGNTOOL%" sign /fd SHA256 /s My /sha1 %CERT% "%OUT%\epiqnnprobe.exe" || exit /b 1
echo BUILD_OK
