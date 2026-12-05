@echo off
cd /d "%~dp0"
set "JAVA_HOME=C:\Users\lin17\.jdks\openjdk-25.0.2"
set "PYTHON=C:\Users\lin17\.workbuddy\binaries\python\versions\3.13.12\python.exe"
echo Launching Minecraft 26.3 Hardware Path Tracer (PT + RTXDI + NRD RELAX + FSR 2)...
call gradlew.bat :mod:runClient -Ppt.present=true -Ppt.enabled=false -Ppt.terrain=false -Ppt.validation=false --offline --console=plain
pause
