@echo off
rem Drop a model (.fbx, .obj, .stl, .pmx) onto this file. A pose: see convert_model.py --help.
setlocal
set FURY_CONVERT_PAUSE=1
where py >nul 2>nul && (py -3 "%~dp0convert_model.py" %* & goto :eof)
where python >nul 2>nul && (python "%~dp0convert_model.py" %* & goto :eof)
echo Python 3 was not found. Install it from python.org (and: pip install numpy) and try again.
pause
