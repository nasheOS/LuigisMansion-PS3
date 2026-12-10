@echo off
rem Build dist\EBOOT.BIN (fake-signed SELF, for manual USRDIR installs) and
rem dist\LuigisMansionPS3.pkg (installable from XMB > Install Package Files on CFW/HEN).
rem Uses PSDK3v2's fake_scetool + Python 2.7 sfo.py/pkg.py (the classic homebrew PKG recipe).
rem Usage: make_pkg.bat [psdk3v2_dir]   (default C:\PSDK3v2). Run from the PS3 folder.
setlocal
set PSDK3V2=%~1
if "%PSDK3V2%"=="" set PSDK3V2=C:\PSDK3v2
set PY=%PSDK3V2%\mingw\Python27\python.exe
set BIN=%PSDK3V2%\ps3dev\bin
set FLAGS=--self-app-version=0001000000000000 --sce-type=SELF --compress-data=TRUE --self-add-shdrs=TRUE --skip-sections=FALSE --key-revision=1 --self-auth-id=1010000001000003 --self-vendor-id=01000002 --self-fw-version=0003004000000000
set CID=UP0001-LM3600001_00-0000000000000000
set PYTHONPATH=%BIN%

if not exist lm_ps3.elf (
  echo lm_ps3.elf not found: build first with build_ps3.sh or the VS2012 project.
  exit /b 1
)
if not exist dist\pkg\USRDIR mkdir dist\pkg\USRDIR
copy /y "%BIN%\ICON0.PNG" dist\pkg\ICON0.PNG >nul

echo == strip ELF ==
set SDK=%SCE_PS3_ROOT%
if "%SDK%"=="" set SDK=C:\usr\local\cell
"%SDK%\host-win32\ppu\bin\ppu-lv2-strip.exe" lm_ps3.elf -o dist\lm_stripped.elf || exit /b 1

echo == standalone EBOOT.BIN (fake-signed APP self) ==
"%BIN%\fake_scetool.exe" --self-type=APP %FLAGS% --encrypt "%CD%\dist\lm_stripped.elf" "%CD%\dist\EBOOT.BIN"
if not exist dist\EBOOT.BIN exit /b 1

echo == NPDRM EBOOT.BIN for the PKG ==
"%BIN%\fake_scetool.exe" --self-type=NPDRM --np-license-type=FREE --np-app-type=EXEC --np-real-fname=EBOOT.BIN %FLAGS% --np-content-id=%CID% --encrypt "%CD%\dist\lm_stripped.elf" "%CD%\dist\pkg\USRDIR\EBOOT.BIN"
if not exist dist\pkg\USRDIR\EBOOT.BIN exit /b 1

echo == PARAM.SFO ==
"%PY%" "%BIN%\sfo.py" --title "Luigi's Mansion" --appid LM3600001 -f sfo.xml dist\pkg\PARAM.SFO || exit /b 1

echo == game files into the PKG ==
if not exist "%~dp0..\GameData\GLMP01_rev0\sys\main.dol" (
  echo GameData\GLMP01_rev0 not found: extract your disc first with Tools\rvz_extract.py.
  echo The PKG is left as executable-only.
  goto :pkgonly
)
if exist dist\pkg\USRDIR\sys rd /s /q dist\pkg\USRDIR\sys
if exist dist\pkg\USRDIR\files rd /s /q dist\pkg\USRDIR\files
xcopy /E /I /Y "%~dp0..\GameData\GLMP01_rev0\sys" "%CD%\dist\pkg\USRDIR\sys" >nul || exit /b 1
xcopy /E /I /Y "%~dp0..\GameData\GLMP01_rev0\files" "%CD%\dist\pkg\USRDIR\files" >nul || exit /b 1
:pkgonly

echo == PKG ==
"%PY%" "%BIN%\pkg.py" --contentid %CID% dist\pkg\ dist\LuigisMansionPS3.pkg || exit /b 1

echo Done:
dir dist\EBOOT.BIN dist\LuigisMansionPS3.pkg
endlocal
