@echo off
rem Crackdown local co-op: two copies on this PC, linked by System Link.
rem   Player 1 (host) = copy A, controller 1 (+ keyboard/mouse)
rem   Player 2 (join) = copy B, controller 2
rem Screen (two monitors or split screen) comes from "Co-op Settings.bat".
rem In game: Campaign > Play Now - Co-op > Host/Join System Link Game.
rem Player 1 picks "Host a game", Player 2 picks "Join another player", then Player 1 launches.
powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0Start-Crackdown.ps1" -Players 2
