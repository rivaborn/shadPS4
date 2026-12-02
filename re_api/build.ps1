<#
purpose: build this fork (branch re-api) on Windows without Visual Studio's LLVM component: the VS 2026 MSVC
         environment (headers, libraries, link.exe, rc.exe), MSYS2 UCRT64's clang-cl, and VS's bundled CMake + Ninja.
         Release, no Discord RPC, no updater. Output: build-re\shadPS4.exe
usage:   powershell -File re_api\build.ps1 [-Clean] [-Jobs 4] [-ClangCl C:\msys64\ucrt64\bin\clang-cl.exe]
used:    2026-12-02, first build of the RE API
status:  active
#>
param([switch]$Clean, [int]$Jobs = 4, [string]$ClangCl = 'C:\msys64\ucrt64\bin\clang-cl.exe')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
if (-not $vs) { throw 'no Visual Studio found (vswhere)' }
# the MSVC environment, taken from vcvars64.bat into this process
cmd.exe /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2]) }
}
$cmakeDir = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake"
$env:PATH = "$cmakeDir\CMake\bin;$cmakeDir\Ninja;$env:PATH"
$build = Join-Path $root 'build-re'
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
$cl = $ClangCl -replace '\\', '/'
& cmake -S $root -B $build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_C_COMPILER=$cl" "-DCMAKE_CXX_COMPILER=$cl" `
    -DENABLE_DISCORD_RPC=OFF -DENABLE_UPDATER=OFF `
    -DHAVE_ENDIAN_H=0 -DRE_API_RT_SHIM=ON "-DCMAKE_EXE_LINKER_FLAGS="
# (-DHAVE_ENDIAN_H=0: MSYS2's clang has an endian.h in its resource folder, so libressl skipped its Windows macros;
#  RE_API_RT_SHIM: our __udivti3 for NativeClock's 128-bit division; MSYS2's compiler-rt archive is MinGW's and drags in
#  its stack-protector symbols)
if ($LASTEXITCODE -ne 0) { throw "configure failed ($LASTEXITCODE)" }
& cmake --build $build -j $Jobs
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
Get-Item (Join-Path $build 'shadPS4.exe') | Select-Object FullName, Length, LastWriteTime
