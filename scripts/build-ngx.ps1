param([string]$Sdk = "build\ngx", [string]$Build = "build")
$ErrorActionPreference = 'Stop'
Set-Location "$PSScriptRoot\.."
$msvc = Get-ChildItem "$Sdk\msvc\Contents\VC\Tools\MSVC" -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1
$cc = 'cl.exe'
$flags = @()
$libs = @()
$headers = $Sdk
$dlls = $Sdk
$lib = "$Sdk\nvsdk_ngx_d.lib"
if (Test-Path "$Sdk\include\nvsdk_ngx.h") {
    $headers = "$Sdk\include"
    $dlls = "$Sdk\lib\Windows_x86_64\rel"
    $lib = "$Sdk\lib\Windows_x86_64\x64\nvsdk_ngx_d.lib"
}
if (!(Test-Path $lib)) { throw "Missing $lib. Pass -Sdk pointing to the NVIDIA DLSS repository." }
if ($msvc) {
    $bin = "$($msvc.FullName)\bin\Hostx64\x64"
    $cc = "$bin\cl.exe"
    $kit = (Resolve-Path "$Sdk\kit\c").Path
    $ver = (Get-ChildItem "$kit\Include" -Directory | Sort-Object Name -Descending | Select-Object -First 1).Name
    $flags += "/I$msvc\include", "/I$kit\Include\$ver\shared", "/I$kit\Include\$ver\um", "/I$kit\Include\$ver\ucrt"
    $libs = @("/LIBPATH:$msvc\lib\x64","/LIBPATH:$kit\um\x64","/LIBPATH:$kit\ucrt\x64")
}
New-Item $Build -ItemType Directory -Force | Out-Null
foreach ($file in 'nvngx_dlss.dll','nvngx_dlssd.dll') {
    $sig=Get-AuthenticodeSignature "$dlls\$file"
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'NVIDIA Corporation') { throw "Invalid NVIDIA signature on $file" }
    Copy-Item "$dlls\$file" -Destination $Build -Force
}
Copy-Item "$Sdk\LICENSE.txt" "$Build\LICENSE-NVIDIA.txt" -Force
& $cc /nologo /std:c++17 /MD /O2 /LD /EHsc "/I$headers" @flags runtime/ngx_bridge.cpp "/Fo$Build\ngx_bridge.obj" "/Fe$Build\stw_ngx.dll" /link @libs $lib advapi32.lib user32.lib d3d11.lib d3dcompiler.lib
if ($LASTEXITCODE) {throw 'NGX module build failed'}
