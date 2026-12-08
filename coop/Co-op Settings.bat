@echo off
rem Opens the crowd and traffic settings window for both co-op copies.
start "" powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0Co-op Settings.ps1"
