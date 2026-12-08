@echo off
setlocal
set "MSVC=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207"
set "KIT=C:\Program Files (x86)\Windows Kits\10"
set "KITVER=10.0.26100.0"

set "PATH=%MSVC%\bin\Hostx64\x64;%KIT%\bin\%KITVER%\x64;%PATH%"
set "INCLUDE=%MSVC%\include;%KIT%\Include\%KITVER%\ucrt;%KIT%\Include\%KITVER%\shared;%KIT%\Include\%KITVER%\um"
set "LIB=%MSVC%\lib\x64;%KIT%\Lib\%KITVER%\ucrt\x64;%KIT%\Lib\%KITVER%\um\x64"

set "ROOT=C:\Users\12984\Documents\AI\TaskbarLabelPicker\native-v2"
set "OUT=%ROOT%\build\tests"
if not exist "%OUT%" mkdir "%OUT%"

cl /nologo /std:c++20 /O1 /MT /EHsc /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR ^
   /I "%ROOT%\app" ^
   "%ROOT%\tests\backend_tests.cpp" ^
   "%ROOT%\app\taskbar_backend.cpp" ^
   "%ROOT%\app\updater.cpp" ^
   /Fe:"%OUT%\backend_tests.exe" ^
   /Fo:"%OUT%\\" ^
   /link user32.lib gdi32.lib shell32.lib shlwapi.lib setupapi.lib ole32.lib oleaut32.lib advapi32.lib crypt32.lib windowscodecs.lib version.lib winhttp.lib bcrypt.lib
if errorlevel 1 exit /b 1

"%OUT%\backend_tests.exe"
