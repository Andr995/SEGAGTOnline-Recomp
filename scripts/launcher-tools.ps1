# Private, pinned toolchain for RecompLauncher. No installation or PATH changes.
param([Parameter(Mandatory)][string]$Cache, [switch]$NeedCompiler)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (!(Test-Path -LiteralPath $tar)) { throw 'Windows tar.exe is missing. Update Windows 10 or 11.' }
$cacheDir = [IO.Directory]::CreateDirectory($Cache).FullName
$temp = [IO.Directory]::CreateDirectory((Join-Path $cacheDir ([guid]::NewGuid().ToString('N')))).FullName

function Expand-VerifiedTool([string]$Name, [string]$Url, [string]$Hash, [string]$Folder, [int]$Strip = 0) {
    Write-Output "Fetching $Name"
    $archive = Join-Path $temp "$Name.zip"
    $client = New-Object Net.WebClient
    try {
        $client.Headers['User-Agent'] = 'SegaGTOnlineRecomp'
        $client.DownloadFile($Url, $archive)
    } finally { $client.Dispose() }
    $stream = [IO.File]::OpenRead($archive)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $actual = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Dispose(); $sha.Dispose() }
    if ($actual -ne $Hash) {
        throw "SHA-256 mismatch for $Name. Stopping before extraction."
    }
    [void][IO.Directory]::CreateDirectory($Folder)
    & $tar -xf $archive -C $Folder "--strip-components=$Strip"
    if ($LASTEXITCODE) { throw "Cannot unpack $Name. Check free space and the installation path." }
}

try {
    $python = Join-Path $cacheDir 'py'
    if (!(Test-Path -LiteralPath "$python\python.exe")) {
        Expand-VerifiedTool Python 'https://www.python.org/ftp/python/3.13.12/python-3.13.12-embed-amd64.zip' '76f238f606250c87c6beac75dccd35ee99070a13490555936abb6cb64ecce3d0' "$temp\py"
        Expand-VerifiedTool Capstone 'https://files.pythonhosted.org/packages/50/e6/6f06fdb6a9ed32b2f7cd9c036b92d5324112c3ef7080f2c71efc367d40dd/capstone-5.0.9-py3-none-win_amd64.whl' '732cedbbb56d42e723f14d7af6387f1454194a820b4b96b56d1e53f865ef85d0' "$temp\py"
        [IO.Directory]::Move("$temp\py", $python)
    }
    $tools = Join-Path $cacheDir 'tools'
    if (!(Test-Path -LiteralPath "$tools\oovpa\OOVPA.h")) {
        Expand-VerifiedTool XbSymbolDatabase 'https://codeload.github.com/Cxbx-Reloaded/XbSymbolDatabase/zip/e0034721ef1bcb683917f70ccbce9d2a80ccc9ae' '09a3f5aab70c4d2eafd4758c7252f77dbe8305469564e4e191fb93d8ac907989' "$temp\db" 1
        [void][IO.Directory]::CreateDirectory("$temp\tools")
        [IO.Directory]::Move("$temp\db\src\OOVPADatabase", "$temp\tools\oovpa")
        Copy-Item -LiteralPath "$temp\db\LICENSE" -Destination "$temp\tools\oovpa\LICENSE-XbSymbolDatabase"
        [IO.Directory]::Move("$temp\tools", $tools)
    }
    if ($NeedCompiler -and !(Test-Path -LiteralPath "$cacheDir\cc\bin\clang.exe")) {
        Expand-VerifiedTool LLVM-MinGW 'https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/llvm-mingw-20261215-ucrt-x86_64.zip' '3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797' "$temp\cc" 1
        [IO.Directory]::Move("$temp\cc", "$cacheDir\cc")
    }
} finally {
    if ((Split-Path -Parent $temp) -eq $cacheDir -and (Split-Path -Leaf $temp) -match '^[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $temp -Recurse -Force
    }
}
