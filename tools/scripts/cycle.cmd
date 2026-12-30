@echo off
rem cycle.cmd <build dir> <tag> [census_cycle.py options]: one lift iteration (build, cached census, diff vs the committed census)
cd /d "%~dp0..\.."
python -I tools\scripts\census_cycle.py %*
exit /b %ERRORLEVEL%
