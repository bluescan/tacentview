@echo off

set "tacentview=.\build_win32_x64_debug_MSVC\ViewerInstall\tacentview.exe"

echo Using %tacentview%

echo Generating Usage
%tacentview% -h > docs\usage.md

echo Generating Examples
%tacentview% -cm > docs\examples.md
