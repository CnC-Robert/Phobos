@echo off
rem Builds the voxel supersampling test. Usage: VoxelSamples.bat <output folder>
set NoDefaultCurrentDirectoryInExePath=
cd /D "%~dp0..\scripts"
call run_vsdevcmd.bat -arch=x86 >nul
cd /D "%~dp0.."
cl /nologo /std:c++20 /O2 /Oy /arch:SSE2 /Zp8 /Gz /GS- /GR- /MT /W3 /wd4530 /wd4731 /wd4740 /DSYR_VER=2 /DHAS_EXCEPTIONS=0 /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /D_WIN32_WINNT=0x0601 /DNTDDI_VERSION=0x06010000 /DPHOBOS_DLL="\"Phobos.dll\"" /Isrc /IYRpp /Fo"%~1\\" /Fe"%~1\VoxelSamples.exe" tests\VoxelSamples.cpp /link /BASE:0x20000000 /DYNAMICBASE:NO /FIXED user32.lib gdi32.lib ole32.lib oleaut32.lib
