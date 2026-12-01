@echo off
rem Builds windows\bin\TagbridgeSetup.exe: the agent, with the shell extension,
rem the Explorer hook and the package manifest embedded (x64, static CRT).
rem Optional: set TB_VERSION=1.2.3 first (releases do); otherwise a dev build,
rem which never updates itself.
setlocal
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if "%TB_VERSION%"=="" set TB_VERSION=0.0.0-dev
set CF=/nologo /std:c++20 /O1 /MT /EHsc /W3 /DUNICODE /D_UNICODE /DNOMINMAX /utf-8 /Fobin\
cl %CF% /LD src\shellext.cpp /Febin\TagbridgeShell.dll /link /DEF:shellext.def ^
  shell32.lib ole32.lib shlwapi.lib user32.lib gdi32.lib advapi32.lib normaliz.lib || exit /b 1
set MH=third_party\minhook\src
cl %CF% /LD /Ithird_party\minhook\include src\dots.cpp %MH%\buffer.c %MH%\hook.c %MH%\trampoline.c %MH%\hde\hde64.c ^
  /Febin\TagbridgeHook.dll /link user32.lib gdi32.lib ole32.lib shell32.lib shlwapi.lib advapi32.lib normaliz.lib msimg32.lib || exit /b 1
rc /nologo /fo bin\setup.res src\setup.rc || exit /b 1
cl %CF% /DTB_VERSION=\"%TB_VERSION%\" src\agent.cpp src\ui.cpp bin\setup.res /Febin\TagbridgeSetup.exe /link /SUBSYSTEM:WINDOWS ^
  shell32.lib ole32.lib shlwapi.lib user32.lib gdi32.lib advapi32.lib d2d1.lib dwrite.lib windowscodecs.lib ^
  dwmapi.lib uxtheme.lib gdiplus.lib normaliz.lib msimg32.lib winhttp.lib || exit /b 1
del bin\*.obj bin\*.exp bin\*.lib bin\*.res 2>nul
echo Built windows\bin\TagbridgeSetup.exe (%TB_VERSION%)
