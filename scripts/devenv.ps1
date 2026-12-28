# Dot-source this to get a working MSVC x64 environment: . scripts\devenv.ps1
#
# We compose INCLUDE/LIB/PATH ourselves rather than calling vcvars64.bat or VsDevCmd.bat. The
# VS 18 Build Tools layout ships no vcvars64.bat, and VsDevCmd.bat resolves its own helpers
# relative to the current directory, which fails in some shells.

$ErrorActionPreference = 'Stop'

# Pick up PATH edits made by installers since this shell started.
$env:PATH = ([Environment]::GetEnvironmentVariable('Path','Machine') + ';' +
             [Environment]::GetEnvironmentVariable('Path','User') + ';' + $env:PATH)

# VS is usually under %ProgramFiles%, but a machine with it on another drive (a D: install)
# has neither the registry-driven paths nor vswhere where they point -- probe every drive's
# Program Files roots too; vswhere itself reports the newest instance wherever it lives.
$pfCandidates = @(${env:ProgramFiles(x86)}, $env:ProgramFiles) +
    (Get-PSDrive -PSProvider FileSystem -ErrorAction SilentlyContinue | ForEach-Object {
        Join-Path $_.Root 'Program Files (x86)'; Join-Path $_.Root 'Program Files' })
$vswhere = $null
foreach ($pf in $pfCandidates) {
    $candidate = Join-Path $pf 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $candidate) { $vswhere = $candidate; break }
}
if (-not $vswhere) { throw 'vswhere.exe not found - install Visual Studio Build Tools' }

$vs = & $vswhere -latest -products * -property installationPath
if (-not $vs) {
    # vswhere knows nothing of an install it didn't register (a copied or relocated tree):
    # probe the same roots for a cl.exe and take its instance root.
    foreach ($pf in $pfCandidates) {
        $cl = Get-ChildItem (Join-Path $pf 'Microsoft Visual Studio\*\*\VC\Tools\MSVC\*\bin\HostX64\x64\cl.exe') -ErrorAction SilentlyContinue |
            Select-Object -First 1
        if ($cl) { $vs = $cl.FullName -replace '\\VC\\Tools\\MSVC\\.*$', ''; break }
    }
}
if (-not $vs) { throw 'vswhere found no Visual Studio installation' }

# Newest toolset that actually has a compiler - VS leaves stub version folders behind.
$msvc = Get-ChildItem (Join-Path $vs 'VC\Tools\MSVC') -Directory -EA Stop |
        Sort-Object Name -Descending |
        Where-Object { Test-Path (Join-Path $_.FullName 'bin\HostX64\x64\cl.exe') } |
        Select-Object -First 1
if (-not $msvc) { throw "no x64 cl.exe under $vs\VC\Tools\MSVC" }

$kits = (Get-ItemProperty 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots' -EA 0).KitsRoot10
if (-not $kits) { $kits = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots' -EA 0).KitsRoot10 }
# An SDK installed off the default drive may have no KitsRoot10 value at all: probe the same
# Program Files roots as for vswhere before giving up.
if (-not $kits) {
    foreach ($pf in $pfCandidates) {
        $candidate = Join-Path $pf 'Windows Kits\10'
        if (Test-Path (Join-Path $candidate 'Include')) { $kits = $candidate; break }
    }
}
if (-not $kits) { throw 'Windows 10/11 SDK not found in the registry' }
$sdk = Get-ChildItem (Join-Path $kits 'Include') -Directory | Sort-Object Name -Descending | Select-Object -First 1

$inc = $sdk.FullName
$lib = Join-Path $kits "Lib\$($sdk.Name)"

$env:PATH = "$(Join-Path $msvc.FullName 'bin\HostX64\x64');$(Join-Path $kits "bin\$($sdk.Name)\x64");$env:PATH"
$env:INCLUDE = @(
    (Join-Path $msvc.FullName 'include')
    (Join-Path $inc 'ucrt'), (Join-Path $inc 'um'), (Join-Path $inc 'shared')
    (Join-Path $inc 'winrt'), (Join-Path $inc 'cppwinrt')
) -join ';'
$env:LIB = @(
    (Join-Path $msvc.FullName 'lib\x64')
    (Join-Path $lib 'ucrt\x64'), (Join-Path $lib 'um\x64')
) -join ';'

Write-Host "msvc $($msvc.Name)   sdk $($sdk.Name)"
