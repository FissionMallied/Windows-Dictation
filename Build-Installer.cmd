@echo off
setlocal EnableExtensions

echo ============================================================================
echo  WinDictate - Release Build ^& Self-Extracting Setup Installer Builder
echo ============================================================================

set "PROJ_DIR=%~dp0"
if "%PROJ_DIR:~-1%"=="\" set "PROJ_DIR=%PROJ_DIR:~0,-1%"

set "MSBUILD_EXE="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do (
        set "MSBUILD_EXE=%%i"
    )
)
if not defined MSBUILD_EXE (
    if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" (
        set "MSBUILD_EXE=C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"
    )
)

if not defined MSBUILD_EXE (
    echo [ERROR] Could not locate Visual Studio MSBuild.exe.
    exit /b 1
)

echo [1/2] Compiling WinDictate.sln ^(Release^|x64^)...
"%MSBUILD_EXE%" "%PROJ_DIR%\WinDictate.sln" /p:Configuration=Release /p:Platform=x64 /m /v:minimal
if errorlevel 1 (
    echo [ERROR] MSBuild compilation failed.
    exit /b 1
)

echo.
echo [2/2] Packaging standalone self-extracting installer ^(WinDictate-Setup.exe^)...
"%PROJ_DIR%\build\bin\Release\WinDictateSetupStub.exe" --pack "%PROJ_DIR%" "%PROJ_DIR%\WinDictate-Setup.exe"
if errorlevel 1 (
    echo [ERROR] Installer packaging failed.
    exit /b 2
)

echo.
echo [SUCCESS] Standalone setup installer created at:
echo   %PROJ_DIR%\WinDictate-Setup.exe
exit /b 0
