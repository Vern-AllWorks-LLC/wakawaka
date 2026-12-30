@echo off
rem Build waka.exe with the Microsoft C compiler. Run from a "Developer Command Prompt for VS".
setlocal
if not exist build mkdir build
cl /nologo /O2 /std:c11 /W3 /D_CRT_SECURE_NO_WARNINGS /Isrc /Fobuild\ /Fewaka.exe src\*.c ws2_32.lib bcrypt.lib advapi32.lib shell32.lib /link /STACK:16777216
if errorlevel 1 exit /b 1
echo Built waka.exe
