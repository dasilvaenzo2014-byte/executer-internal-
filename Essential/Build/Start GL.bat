@echo off
cd /d "%~dp0"
echo GLInjector attendu: build 2026-12-08 hijack-first (voir console au lancement).
if not exist "GLInterface.exe" (
  echo Build GLInterface Release — la sortie va dans internal\Build
  pause
  exit /b 1
)
if exist "GLInjector.exe" for %%F in ("GLInjector.exe") do echo GLInjector.exe %%~zF bytes, modif %%~tF
start "" "%~dp0GLInterface.exe"