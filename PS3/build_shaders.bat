@echo off
rem Compile the RSX back end's Cg shaders offline (sce-cgc) and embed them as binary objects
rem (objcopy -I binary), and assemble fiber_switch.S. VS pre-build step and manual use:
rem   build_shaders.bat <outdir> [cell_sdk]
set OUT=%~1
if "%OUT%"=="" set OUT=objs\shaders
set SDK=%~2
if "%SDK%"=="" set SDK=%SCE_PS3_ROOT%
if "%SDK%"=="" set SDK=C:\usr\local\cell
set CGC=%SDK%\host-win32\Cg\bin\sce-cgc.exe
set OBJCOPY=%SDK%\host-win32\ppu\bin\ppu-lv2-objcopy.exe
set GCC=%SDK%\host-win32\ppu\bin\ppu-lv2-gcc.exe
set SH=%~dp0..\Source\gxrsx\shaders
if not exist "%OUT%" mkdir "%OUT%"
"%GCC%" -c -xassembler-with-cpp -mregnames "%~dp0..\Source\ps3\fiber_switch.S" -o "%OUT%\fiber_switch.ppu.o" || exit /b 1
pushd "%OUT%"
call :build sce_vp_rsx lm_vs.cg lm_vs.vpo
if errorlevel 1 exit /b 1
call :build sce_vp_rsx blit_vs.cg blit_vs.vpo
if errorlevel 1 exit /b 1
call :build sce_fp_rsx blit_fp.cg blit_fp.fpo
if errorlevel 1 exit /b 1
call :build sce_fp_rsx clear_fp.cg clear_fp.fpo
if errorlevel 1 exit /b 1
call :build sce_fp_rsx depthpack_fp.cg depthpack_fp.fpo
if errorlevel 1 exit /b 1
call :buildfp 1 0
if errorlevel 1 exit /b 1
call :buildfp 2 0
if errorlevel 1 exit /b 1
call :buildfp 3 0
if errorlevel 1 exit /b 1
call :buildfp 4 0
if errorlevel 1 exit /b 1
call :buildfp 6 0
if errorlevel 1 exit /b 1
call :buildfp 8 0
if errorlevel 1 exit /b 1
call :buildfp 1 1
if errorlevel 1 exit /b 1
call :buildfp 2 1
if errorlevel 1 exit /b 1
call :buildfp 3 1
if errorlevel 1 exit /b 1
call :buildfp 4 1
if errorlevel 1 exit /b 1
popd
exit /b 0

:build
"%CGC%" -quiet -profile %1 -o %3 "%SH%\%2" || exit /b 1
"%OBJCOPY%" -I binary -O elf64-powerpc-celloslv2 -B powerpc %3 %~n3.o || exit /b 1
exit /b 0

:buildfp
"%CGC%" -quiet -profile sce_fp_rsx -DNUM_STAGES=%1 -DWITH_IND=%2 -o lm_fp%1_%2.fpo "%SH%\lm_fp.cg" || exit /b 1
"%OBJCOPY%" -I binary -O elf64-powerpc-celloslv2 -B powerpc lm_fp%1_%2.fpo lm_fp%1_%2.o || exit /b 1
exit /b 0
