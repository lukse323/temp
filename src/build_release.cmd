@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
if errorlevel 1 (echo vcvars failed & exit /b 1)
cd /d "%~dp0"
if not exist release mkdir release
rem Builds src\release\dxgi.dll.
set SDK=C:\Program Files (x86)\Windows Kits\10
set SDKV=10.0.26100.0
set INC=/I "%SDK%\Include\%SDKV%\ucrt" /I "%SDK%\Include\%SDKV%\um" /I "%SDK%\Include\%SDKV%\shared"
rem MinHook v1.3.4 (third_party\minhook, BSD-2): detours used by the proxy and gameplay fixes
if not exist release\minhook mkdir release\minhook
cl /nologo /c /O2 /W3 %INC% /Fo"release\\minhook\\" ^
  third_party\minhook\src\buffer.c third_party\minhook\src\hook.c third_party\minhook\src\trampoline.c ^
  third_party\minhook\src\hde\hde64.c
if errorlevel 1 (echo MINHOOK BUILD FAILED & exit /b 1)
cl /nologo /LD /O2 /EHsc /std:c++17 /W3 /DFIX_RELEASE /Fo"release\\" %INC% ^
  dxgi_proxy.cpp release\minhook\buffer.obj release\minhook\hook.obj ^
  release\minhook\trampoline.obj release\minhook\hde64.obj ^
  /link /DEF:dxgi.def /OUT:release\dxgi.dll /IMPLIB:release\dxgi_proxy.lib user32.lib ^
  /LIBPATH:"%SDK%\Lib\%SDKV%\ucrt\x64" ^
  /LIBPATH:"%SDK%\Lib\%SDKV%\um\x64"
if errorlevel 1 (echo BUILD FAILED & exit /b 1)
echo BUILD OK
dir release\dxgi.dll
