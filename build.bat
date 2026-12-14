@echo off
rem Build from an "x64 Native Tools Command Prompt for VS".
rem Set NGX to your clone of https://github.com/NVIDIA/DLSS first, e.g.:  set NGX=C:\src\DLSS
if "%NGX%"=="" (
  echo Set NGX to your clone of https://github.com/NVIDIA/DLSS, e.g.  set NGX=C:\src\DLSS
  exit /b 1
)
cl /nologo /LD /O2 /MT /EHsc /std:c++17 /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
  /I"%NGX%\include" /Iminhook\include ^
  cotw_dlss.cpp minhook\src\hook.c minhook\src\buffer.c minhook\src\trampoline.c minhook\src\hde\hde64.c ^
  /Fe:XINPUT9_1_0.dll ^
  /link /DEF:xinput9_1_0.def "%NGX%\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib" d3d11.lib dxgi.lib d3dcompiler.lib user32.lib advapi32.lib
if errorlevel 1 exit /b 1
echo.
echo Built XINPUT9_1_0.dll.  Copy it to the game folder together with cotw_dlss.ini and
echo %NGX%\lib\Windows_x86_64\rel\nvngx_dlss.dll   (same clone, so the DLL matches the headers)
