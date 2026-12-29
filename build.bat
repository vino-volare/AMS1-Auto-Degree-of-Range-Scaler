@echo off
setlocal
rem Run in "x86 Native Tools Command Prompt for VS"
cd /d "%~dp0"

set "TARGET=.\target"
set "DEV=.\dev"
set "ARTIFACTS=.\target\artifacts"
set "PLUGINS=%ARTIFACTS%\Plugins"
set "OUTPUT=.\output"
if not exist "%DEV%\" mkdir "%DEV%" || exit /b 1
if not exist "%ARTIFACTS%\" mkdir "%ARTIFACTS%" || exit /b 1
if not exist "%PLUGINS%\" mkdir "%PLUGINS%" || exit /b 1
if not exist "%OUTPUT%\" mkdir "%OUTPUT%" || exit /b 1

cl /nologo /LD /O2 /EHsc /MT /utf-8 src/dinput8_proxy.cpp /Fe:target/artifacts/dinput8.dll /link /DEF:src/dinput8.def
cl /nologo /LD /O2 /EHsc /MT /utf-8 src/DorPlugin.cpp /Fe:target/artifacts/DorScaler.dll

copy /y ".\src\dor_scaler.ini" "%ARTIFACTS%\"
copy /y ".\README.md" "%TARGET%\"
copy /y ".\LICENSE.md" "%TARGET%\"

for %%E in (exp lib) do (
  if exist "%ARTIFACTS%\*.%%E" move /y "%ARTIFACTS%\*.%%E" "%DEV%\"
)
for %%E in (dll) do (
  if exist "%ARTIFACTS%\DorScaler.%%E" move /y "%ARTIFACTS%\DorScaler.%%E" "%PLUGINS%\"
)
powershell -NoProfile -ExecutionPolicy Bypass -Command "Compress-Archive -Path '.\target\*' -DestinationPath '.\output\ams1_dor_scaler.zip' -Force"
endlocal