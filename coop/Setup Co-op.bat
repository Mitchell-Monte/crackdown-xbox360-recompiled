@echo off
rem One-time setup: makes Player 2's copy (B) from Player 1's copy (A). Install the game in A first.
powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0Setup-Coop.ps1"