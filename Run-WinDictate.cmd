@echo off
setlocal
set "EXE=%~dp0build\bin\Release\WinDictate.exe"
if exist "%EXE%" (
    start "" "%EXE%"
    exit /b 0
)
echo Building WinDictate Release x64 with Visual Studio 2022...
set "MSBUILD=C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"
if exist "%MSBUILD%" (
    "%MSBUILD%" "%~dp0WinDictate.sln" /p:Configuration=Release /p:Platform=x64 /m /v:minimal
    if exist "%EXE%" (
        start "" "%EXE%"
        exit /b 0
    )
)
echo Could not find or build WinDictate.exe. Open WinDictate.sln in Visual Studio 2022 and press F5.
pause
