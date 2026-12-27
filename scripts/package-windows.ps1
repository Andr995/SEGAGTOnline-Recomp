# Export the Git index into an isolated folder, never the working build or user profile.
param([switch]$Zip)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    $machine = & gcc -dumpmachine
    if ($LASTEXITCODE -or $machine -ne 'x86_64-w64-mingw32') { throw 'Use an x64 MinGW-w64 GCC toolchain.' }
    $base = 'build/package-' + [guid]::NewGuid().ToString('N')
    $stage = "$base/SegaGTOnline-Recomp-Windows-x64"
    $files = @(git ls-files -- README.md LICENSE THIRD_PARTY.md VERSION build_id.txt recomplauncher.json build.ps1 build.bat 'Play.bat' 'Play DX12.bat' requirements.txt scripts runtime tools docs)
    if ($LASTEXITCODE) { throw 'Run this script from a Git checkout.' }
    $files = @($files | Where-Object {
        $_ -notmatch '/' -or
        $_ -match '^scripts/(setup|prepare|build-ngx|fetch_oovpa|launcher-tools)\.ps1$' -or
        $_ -match '^runtime/[\w_]+\.(c|cpp|h|hlsl|rc)$' -or
        $_ -match '^runtime/data/(xboxkrnl\.def|libnames\.txt|patches\.txt|supported_xbe\.sha256)$' -or
        $_ -match '^tools/[\w_]+\.(py|c)$' -or
        $_ -match '^tools/dxr/(COPYING|COPYING\.LGPL|DISCLAIMER\.PD|include/d3d12\.(h|idl))$' -or
        $_ -match '^docs/[\w_]+\.md$'
    })
    git checkout-index "--prefix=$stage/" -- $files
    if ($LASTEXITCODE) { throw 'Cannot export indexed sources.' }

    Push-Location $stage
    try {
        & .\build.ps1 -CC gcc
        $manifest = Get-Content -LiteralPath recomplauncher.json -Raw -Encoding UTF8 | ConvertFrom-Json
        $hash = (Get-Content runtime/data/supported_xbe.sha256 -Raw).Trim().Substring(0,8)
        $key = (Get-Content build_id.txt -Raw).Trim()
        if ($manifest.repo -ne 'Andr995/SEGAGTOnline-Recomp' -or
            $manifest.start.program[0] -ne 'build/SegaGTOnlineRecomp.exe' -or
            $manifest.prepare.program[0] -ne $manifest.start.program[0] -or
            $manifest.prepare.done[0] -ne "{data}/lifted/$hash-$key/lifted.dll") {
            throw 'RecompLauncher manifest does not match this build.'
        }
        $imports = & objdump -p build/SegaGTOnlineRecomp.exe
        if ($LASTEXITCODE) { throw 'Cannot inspect runtime imports.' }
        $external = $imports | Select-String 'DLL Name:\s+(lib(winpthread|gcc|stdc\+\+|ssp|atomic)|msys-|cygwin)'
        if ($external) { throw "Non-portable toolchain dependency: $external" }
        foreach ($file in 'build/SegaGTOnlineRecomp.exe','build/libstw.dll.a','build_id.txt','Play.bat','scripts/fetch_oovpa.ps1','scripts/launcher-tools.ps1','runtime/data/supported_xbe.sha256','tools/lift.py','tools/compile_lifted.py') {
            if (!(Test-Path -LiteralPath $file -PathType Leaf) -or !(Get-Item -LiteralPath $file).Length) { throw "Missing $file" }
        }
        $unexpected = Get-ChildItem build -Recurse -File | Where-Object { $_.Name -notin 'SegaGTOnlineRecomp.exe','libstw.dll.a','xbe_id.h' }
        if ($unexpected) { throw "Unexpected output: $unexpected" }
    } finally { Pop-Location }

    $path = (Resolve-Path $stage).Path
    if ($Zip) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [System.IO.Compression.ZipFile]::CreateFromDirectory($path, "$path.zip")
        Write-Host "ZIP: $path.zip"
    }
    if ($env:GITHUB_OUTPUT) { "path=$stage" | Out-File -FilePath $env:GITHUB_OUTPUT -Encoding utf8 -Append }
    Write-Host "Package: $path"
} finally { Pop-Location }
