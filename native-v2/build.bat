@echo off
setlocal
set "MSVC=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207"
set "KIT=C:\Program Files (x86)\Windows Kits\10"
set "KITVER=10.0.26100.0"

set "PATH=%MSVC%\bin\Hostx64\x64;%KIT%\bin\%KITVER%\x64;%PATH%"
set "INCLUDE=%MSVC%\include;%KIT%\Include\%KITVER%\ucrt;%KIT%\Include\%KITVER%\shared;%KIT%\Include\%KITVER%\um;%KIT%\Include\%KITVER%\winrt;%KIT%\Include\%KITVER%\cppwinrt"
set "LIB=%MSVC%\lib\x64;%KIT%\Lib\%KITVER%\ucrt\x64;%KIT%\Lib\%KITVER%\um\x64"

set "ROOT=C:\Users\12984\Documents\AI\TaskbarLabelPicker\native-v2"
set "OUT=%ROOT%\build"
if not exist "%OUT%" mkdir "%OUT%"

echo === Step 1: Compile taskbar-hook.dll ===
cl /nologo /std:c++20 /O1 /Os /GL /MT /EHsc /LD /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR ^
   /I "%ROOT%\hook" ^
   "%ROOT%\hook\hook_entry.cpp" ^
   "%ROOT%\hook\minhook_x64.cpp" ^
   "%ROOT%\hook\symbol_resolver.cpp" ^
   /Fe:"%OUT%\taskbar-hook.dll" ^
   /Fo:"%OUT%\\" ^
   /link /LTCG /OPT:REF /OPT:ICF ole32.lib oleaut32.lib runtimeobject.lib advapi32.lib shell32.lib user32.lib dbghelp.lib winhttp.lib
if errorlevel 1 exit /b 1

echo === Step 1.5: Pack payload.cab (LZX21) ===
python "%ROOT%\pack_cab.py"
if errorlevel 1 exit /b 1

echo === Step 2: Compile resources.rc ===
rc /nologo /c 65001 /fo "%OUT%\resources.res" "%ROOT%\app\resources.rc"
if errorlevel 1 exit /b 1

echo === Step 3: Compile TaskbarLabelPicker.exe ===
cl /nologo /std:c++20 /O1 /Os /GL /MT /EHsc /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR ^
   /I "%ROOT%\app" ^
   "%ROOT%\app\main.cpp" ^
   "%ROOT%\app\taskbar_backend.cpp" ^
   "%ROOT%\app\updater.cpp" ^
   "%OUT%\resources.res" ^
   /Fe:"%OUT%\TaskbarLabelPicker.exe" ^
   /Fo:"%OUT%\\" ^
   /link /SUBSYSTEM:WINDOWS /LTCG /OPT:REF /OPT:ICF user32.lib gdi32.lib dwmapi.lib shell32.lib shlwapi.lib setupapi.lib ole32.lib oleaut32.lib advapi32.lib crypt32.lib windowscodecs.lib version.lib winhttp.lib bcrypt.lib
if errorlevel 1 exit /b 1

echo === Done ===
dir "%OUT%\taskbar-hook.dll" "%OUT%\TaskbarLabelPicker.exe"
