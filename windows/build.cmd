@echo off
rem Builds tagbridge.exe, TagbridgeShell.dll and Tagbridge.msix into windows\bin (x64, static CRT).
setlocal
set VS=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools
if not exist "%VS%" set VS=%ProgramFiles%\Microsoft Visual Studio\2022\Community
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
set CF=/nologo /std:c++20 /O1 /MT /EHsc /W3 /DUNICODE /D_UNICODE /DNOMINMAX /utf-8 /Fobin\
cl %CF% src\agent.cpp src\ui.cpp /Febin\tagbridge.exe /link /SUBSYSTEM:WINDOWS ^
  shell32.lib ole32.lib shlwapi.lib user32.lib gdi32.lib advapi32.lib d2d1.lib dwrite.lib windowscodecs.lib ^
  dwmapi.lib uxtheme.lib gdiplus.lib normaliz.lib msimg32.lib || exit /b 1
cl %CF% /LD src\shellext.cpp /Febin\TagbridgeShell.dll /link /DEF:shellext.def ^
  shell32.lib ole32.lib shlwapi.lib user32.lib gdi32.lib advapi32.lib normaliz.lib || exit /b 1
set MH=third_party\minhook\src
cl %CF% /LD /Ithird_party\minhook\include src\dots.cpp %MH%\buffer.c %MH%\hook.c %MH%\trampoline.c %MH%\hde\hde64.c ^
  /Febin\TagbridgeHook.dll /link user32.lib gdi32.lib ole32.lib shell32.lib shlwapi.lib advapi32.lib normaliz.lib msimg32.lib || exit /b 1
rem Sparse package manifest for the Windows 11 context menu.
xcopy /y /q package bin\package\ >nul
del bin\*.obj bin\*.exp bin\*.lib 2>nul
echo Built windows\bin
