@echo off
rem Drop data00, data02 or data03.psarc (or the game folder) onto this file.
setlocal
set FURY_EXTRACT_PAUSE=1
where py >nul 2>nul && (py -3 "%~dp0extract_game_models.py" %1 & goto :eof)
where python >nul 2>nul && (python "%~dp0extract_game_models.py" %1 & goto :eof)
echo Python 3 was not found. Install it from python.org and try again.
pause
