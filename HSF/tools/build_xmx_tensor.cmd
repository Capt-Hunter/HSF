@echo off
rem Compiles XeMFG's tensor-core kernels (shaders\xemfg_tensor\xefg_cuda_layers.cu) into the .fatbin next to them, which the add-on and the helper carry.
rem Only needed after a change to the kernels: the compiled file is in the repository. Needs NVIDIA's CUDA Toolkit 13.2 compiler (nvcc 13.2.51).
rem Usage: tools\build_xmx_tensor.cmd [folder of the toolkit, default ..\_cuda\13.2.0]
rem The unchanged kernels must give SHA-256 2ffae52e7878ae7e374ff953b864204f079c3199dc904b2ce7ecf8b37ee130f7, as at their author's.
setlocal
set TOOLKIT=%~1
if "%TOOLKIT%"=="" set TOOLKIT=%~dp0..\..\_cuda\13.2.0
for %%I in ("%TOOLKIT%") do set TOOLKIT=%%~fI
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
cd /d "%~dp0..\shaders\xemfg_tensor" || exit /b 1
"%TOOLKIT%\bin\nvcc.exe" -fatbin -O3 -allow-unsupported-compiler -gencode arch=compute_75,code=sm_75 -gencode arch=compute_86,code=sm_86 -gencode arch=compute_89,code=sm_89 -gencode arch=compute_120,code=sm_120 -o xefg_cuda_layers.fatbin xefg_cuda_layers.cu || exit /b 1
certutil -hashfile xefg_cuda_layers.fatbin SHA256
