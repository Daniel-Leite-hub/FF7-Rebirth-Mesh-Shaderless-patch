@echo off
rem Builds dxasm.exe and wavefix.exe (DXIL tools using dxcompiler.dll from next to the exe).
setlocal
pushd "%~dp0"
call ..\vc.cmd cl /nologo /O2 /EHsc /std:c++17 /W3 dxasm.cpp /Fe:dxasm.exe || goto fail
call ..\vc.cmd cl /nologo /O2 /EHsc /std:c++17 /W3 wavefix.cpp /Fe:wavefix.exe d3d12.lib || goto fail
popd
echo converter tools build ok
exit /b 0
:fail
popd
exit /b 1
