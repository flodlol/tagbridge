@echo off
call "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
cl /nologo /EHsc /DUNICODE /D_UNICODE /O1 menutest.cpp ole32.lib shell32.lib shlwapi.lib user32.lib >nul && cl /nologo /EHsc /DUNICODE /D_UNICODE /O1 tbsend.cpp user32.lib >nul && echo ok
del *.obj 2>nul
