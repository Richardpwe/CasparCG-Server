@echo off
setlocal

set BUILD_ARCHIVE_NAME=casparcg_server
set BUILD_VCVARSALL=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat
set BUILD_7ZIP=C:\Program Files\7-Zip\7z.exe

@REM Github Actions has Enterprise available
if DEFINED CI set BUILD_VCVARSALL=C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat

:: Clean and enter shadow build folder
echo Cleaning...
if exist dist rmdir dist /s /q || goto :error
mkdir dist || goto :error

:: Setup VC++ environment
echo Setting up VC++...
call "%BUILD_VCVARSALL%" amd64 || goto :error

:: Run cmake
cd dist || goto :error
set "ENABLE_OGRAF=OFF"
if /I "%CASPARCG_ENABLE_OGRAF%"=="ON" set "ENABLE_OGRAF=ON"
cmake -G "Visual Studio 17 2022" -A x64 -DENABLE_OGRAF=%ENABLE_OGRAF% ..\src || goto :error

:: Build with MSBuild
echo Building...
msbuild "CasparCG Server.sln" /t:Clean /p:Configuration=Release || goto :error
msbuild "CasparCG Server.sln" /p:Configuration=Release /m:%NUMBER_OF_PROCESSORS% || goto :error

:: Run tests before packaging
echo Testing...
if "%ENABLE_OGRAF%"=="ON" (
    where node >nul || goto :error
    call npm ci --prefix ..\src\modules\ograf\tests --ignore-scripts --no-audit --no-fund || goto :error
)
set "PATH=%CD%\shell\Release;%PATH%"
ctest --test-dir . -C Release -E "^ograf[.]" --no-tests=error --output-on-failure || goto :error
if "%ENABLE_OGRAF%"=="ON" (
    ctest --test-dir . -C Release -R "^ograf[.]" --no-tests=error --output-on-failure || goto :error
)

:: Create server folder to later zip
set SERVER_FOLDER=casparcg_server
call ..\tools\windows\package.bat .. || goto :error

:: Create zip file
echo Creating zip...
if exist "%BUILD_ARCHIVE_NAME%.zip" unlink "%BUILD_ARCHIVE_NAME%.zip" || goto :error
"%BUILD_7ZIP%" a "%BUILD_ARCHIVE_NAME%.zip" ".\%SERVER_FOLDER%\*" || goto :error

:: Skip exiting with failure
goto :EOF

:error
exit /b %errorlevel%
