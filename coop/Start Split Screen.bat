@echo off
rem Crackdown co-op on one monitor: Player 1 on the top half, Player 2 on the bottom half.
powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0Start-Crackdown.ps1" -Players 2 -Screen split
