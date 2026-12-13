@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if not exist obj mkdir obj
if not exist obj\imgui_mt mkdir obj\imgui_mt
cl /nologo /std:c++17 /O2 /EHsc /MT /W3 /DNDEBUG /DUNICODE /D_UNICODE /Fo"obj\\" /LD dll\replay_player.cpp /Fe"bin\GGSTheater.dll" /link psapi.lib user32.lib advapi32.lib || exit /b 1
rc /nologo /fo obj\app.res res\app.rc || exit /b 1
if not exist obj\imgui_mt\imgui_widgets.obj (
  cl /nologo /std:c++17 /O2 /EHsc /MT /W3 /DNDEBUG /c /I third_party\imgui /Fo"obj\imgui_mt\\" third_party\imgui\imgui.cpp third_party\imgui\imgui_draw.cpp third_party\imgui\imgui_tables.cpp third_party\imgui\imgui_widgets.cpp third_party\imgui\backends\imgui_impl_dx11.cpp third_party\imgui\backends\imgui_impl_win32.cpp || exit /b 1
)
cl /nologo /std:c++17 /O2 /EHsc /MT /W3 /DNDEBUG /DUNICODE /D_UNICODE /I third_party\zlib\include /I third_party\imgui /Fo"obj\\" launcher\main.cpp launcher\gui.cpp obj\imgui_mt\*.obj obj\app.res /Fe"bin\GGSTheater.exe" /link /DEPENDENTLOADFLAG:0x800 third_party\zlib\lib\zlib.lib bcrypt.lib winhttp.lib crypt32.lib shell32.lib ole32.lib advapi32.lib user32.lib d3d11.lib d3dcompiler.lib dxgi.lib windowscodecs.lib shlwapi.lib || exit /b 1
echo BUILD OK
