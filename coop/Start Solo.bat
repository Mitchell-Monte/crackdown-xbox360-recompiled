@echo off
rem Crackdown for one player: copy A only, fullscreen on the primary monitor, controller 1.
powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0Start-Crackdown.ps1" -Players 1
