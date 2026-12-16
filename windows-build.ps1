#Requires -Version 5.1
<#
.SYNOPSIS
    Build + smoke-test Audinaut on Windows.
.DESCRIPTION
    Configures and builds the app with CMake + Visual Studio, then
    smoke-tests the exe (it builds the UI, enumerates devices and
    quits with exit code 0/1).

    Run it like this:
        powershell -ExecutionPolicy Bypass -File .\windows-build.ps1
        powershell -ExecutionPolicy Bypass -File .\windows-build.ps1 -AsioSdkPath C:\SDKs\asiosdk

    Prerequisites: Visual Studio 2022 (Desktop development with C++),
    CMake on the PATH, Git on the PATH. The first configure downloads
    JUCE 8.0.8 from GitHub - allow a few minutes.

    ASIO (v2.1.0): JUCE_ASIO defaults to 0 in JUCE 8.0.8, so without
    the Steinberg ASIO SDK the driver list has no ASIO at all - even
    though ASIO drivers are installed. The SDK headers are NOT
    bundled with JUCE (licence). This script looks for them in
    -AsioSdkPath, then in the usual unpack locations, then fetches
    the GPLv3 ASIO SDK 2.3 (surge-synthesizer/sst-plugininfra,
    libs/asiosdk) by sparse git clone into build\_deps\asiosdk.
    The SDK is recognised by common\iasiodrv.h - a folder that
    merely has the right name does not count. An ASIO *driver*
    (ASIO4ALL, Focusrite USB ASIO, ...) is not the SDK.
#>
param([string]$AsioSdkPath = '')

$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSCommandPath)

function Check-Tool ($name) {
    if (-not (Get-Command $name -ErrorAction SilentlyContinue)) {
        throw "$name was not found on the PATH. Install it, open a fresh PowerShell, then run this script again."
    }
    Write-Host "$name : $(& $name --version | Select-Object -First 1)"
}

function Find-AsioSdk ($explicitPath) {
    # Recognised by the one header JUCE actually needs (iasiodrv.h),
    # so a folder that merely has the right name is not mistaken
    # for the SDK.
    $candidates = @($explicitPath) + @(
        (Join-Path $PSScriptRoot 'external\asiosdk'),
        (Join-Path $env:USERPROFILE 'Downloads\asiosdk'),
        'C:\SDKs\asiosdk',
        (Join-Path $PSScriptRoot 'build\_deps\asiosdk'))
    foreach ($c in $candidates) {
        if ($c -and (Test-Path (Join-Path $c 'common\iasiodrv.h'))) { return $c }
    }
    return $null
}

Write-Host "`n=== Checking tools ===" -ForegroundColor Cyan
Check-Tool 'git'
Check-Tool 'cmake'

Write-Host "`n=== ASIO SDK ===" -ForegroundColor Cyan
$sdk = Find-AsioSdk $AsioSdkPath
if (-not $sdk) {
    # Fetch the GPLv3 ASIO SDK 2.3 headers (surge-synthesizer's
    # sst-plugininfra vendors them under libs/asiosdk). Sparse clone
    # so only that folder is downloaded.
    $sdk = Join-Path $PSScriptRoot 'build\_deps\asiosdk'
    $tmp = Join-Path $env:TEMP 'sst-plugininfra-asiosdk'
    Write-Host "ASIO SDK not found - fetching it (GPLv3 ASIO SDK 2.3)..."
    if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
    git clone --depth 1 --filter=blob:none --sparse `
        https://github.com/surge-synthesizer/sst-plugininfra.git $tmp
    git -C $tmp sparse-checkout set libs/asiosdk
    New-Item -ItemType Directory -Force -Path $sdk | Out-Null
    Copy-Item (Join-Path $tmp 'libs\asiosdk\*') $sdk -Recurse -Force
    Remove-Item $tmp -Recurse -Force
    $sdk = Find-AsioSdk $sdk
}
if ($sdk) {
    Write-Host "ASIO SDK found: $sdk - ASIO will be enabled."
} else {
    Write-Host "WARNING: ASIO SDK not found - the build will have no ASIO driver type." -ForegroundColor Yellow
    Write-Host "Download the Steinberg ASIO SDK, unpack it, and re-run with -AsioSdkPath <folder>."
}

# ASIO4ALL Private API header check (v2.2.4, values fixed in
# v2.2.5): Audinaut's panel capture/restore uses ASIO4ALL's
# proprietary Private API v2.0 (Source/Asio4AllPrivate.h). Its
# official header iaa4aprv.h is NOT in the Steinberg ASIO SDK and
# no public copy could be found, so the flag values were verified
# by REA analysis of the ASIO4ALL 2.22 binary (11 Dec 2026) and
# match ASIO4ALL's official User Registry Settings doc. If an official
# header IS on this PC (from ASIO4ALL's developer resources /
# sample application), this step copies it into the tree and
# verifies its A4A_FLAG_* values against the ones Audinaut was
# built with - a mismatch ABORTS the build, because writing wrong
# flag bits would corrupt the ASIO4ALL panel. If no official
# header is found, the build continues with a warning: the
# runtime verification gate in Asio4AllPrivate.cpp is then the
# safety net, and the README's PC test (save a preset, change the
# panel by hand, load it back, watch the panel flip) is the real
# verification. Get the header from https://asio4all.org/about/
# developer-resources/private-api-v2-0/ and drop iaa4aprv.h into
# external\asio4all-private\ to run this check.
Write-Host "`n=== ASIO4ALL Private API header check ===" -ForegroundColor Cyan
$a4aCandidates = @(
    (Join-Path $PSScriptRoot 'external\asio4all-private\iaa4aprv.h'),
    (Join-Path $env:USERPROFILE 'Downloads\asio4all-private\iaa4aprv.h'),
    (Join-Path $env:USERPROFILE 'Downloads\iaa4aprv.h'),
    'C:\SDKs\asio4all-private\iaa4aprv.h')
$a4aHeader = $null
foreach ($c in $a4aCandidates) { if ($c -and (Test-Path $c)) { $a4aHeader = $c; break } }
if ($a4aHeader) {
    $a4aDest = Join-Path $PSScriptRoot 'external\asio4all-private\iaa4aprv.h'
    if ($a4aHeader -ne $a4aDest) {
        New-Item -ItemType Directory -Force -Path (Split-Path $a4aDest) | Out-Null
        Copy-Item $a4aHeader $a4aDest -Force
    }
    Write-Host "Official iaa4aprv.h found: $a4aHeader - checking flag values..."
    $a4aText = Get-Content $a4aDest -Raw
    $expected = @{ 'A4A_FLAG_HWBUFFER' = 0x00010000; 'A4A_FLAG_FORCESRC' = 0x00020000; 'A4A_FLAG_FORCE16' = 0x00040000; 'A4A_FLAG_RTAUDIO' = 0x00080000; 'A4A_FLAG_PULLMODE' = 0x00200000; 'A4A_FLAG_RUNNING' = 0x10000000; 'A4A_FLAG_ERROR' = 0x20000000; 'A4A_FLAG_AVAILABLE' = 0x40000000; 'A4A_FLAG_ENABLED' = 0x80000000 }
    foreach ($name in $expected.Keys) {
        $m = [regex]::Match($a4aText, "#define\s+$name\s+(0x[0-9A-Fa-f]+|\d+)")
        if (-not $m.Success) {
            Write-Host "WARNING: $name not found as a #define in the official header - could not verify it." -ForegroundColor Yellow
            continue
        }
        $got = $m.Groups[1].Value
        $want = $expected[$name]
        # Compare numerically (Int64 - ENABLED is 0x80000000, which
        # overflows a signed 32-bit int) so 0x80000000, 2147483648
        # and (1u << 31)-style spellings that parse as numbers all
        # compare equal to the REA-confirmed value.
        $gotValue = if ($got -match '^0x') { [Convert]::ToInt64($got.Substring(2), 16) } else { [Int64]$got }
        if ($gotValue -ne [Int64]$want) {
            throw "ASIO4ALL flag mismatch: official iaa4aprv.h says $name = $got but Source/Asio4AllPrivate.h was built with $('0x{0:x8}' -f [Int64]$want) (REA-confirmed, v2.2.5). DO NOT SHIP THIS BUILD - fix the flag values in Source/Asio4AllPrivate.h first (see its header comment)."
        }
        Write-Host "  $name = $got (matches)"
    }
    Write-Host "Official header flag values match - proceeding."
} else {
    Write-Host "WARNING: no official iaa4aprv.h found on this PC - flag values are the REA-confirmed ones in Source/Asio4AllPrivate.h (v2.2.5)." -ForegroundColor Yellow
    Write-Host "The runtime verification gate is the safety net; run the README v2.2.5 PC test before trusting a preset to flip the panel."
}

Write-Host "`n=== Configuring (first run downloads JUCE - allow a few minutes) ===" -ForegroundColor Cyan
$cmakeArgs = @('-B', 'build')
if ($sdk) { $cmakeArgs += "-DAUDINAUT_ASIO_SDK_PATH=$sdk" }
cmake @cmakeArgs

# The install zip's file timestamps are in the build VM's timezone
# (UTC), so on a PC in SGT they read 8 hours older than the object
# files from the previous build - MSBuild then skips recompiling
# the app sources and links a stale exe (Dec 2026: the "2.2.0"
# build linked the 2.1.0 UI because MainComponent.obj was newer
# than the extracted MainComponent.cpp). Delete the app's
# intermediate objects so the app sources always rebuild; the
# cached JUCE libraries and ASIO SDK are left alone.
foreach ($d in @('build\Audinaut.dir', 'build\Audinaut_rc_lib.dir')) {
    if (Test-Path $d) {
        Write-Host "Removing stale intermediates: $d"
        Remove-Item $d -Recurse -Force
    }
}

Write-Host "`n=== Building (Release, all CPU cores) ===" -ForegroundColor Cyan
cmake --build build --config Release --parallel

$exe = Join-Path $PSScriptRoot 'build\Audinaut_artefacts\Release\Audinaut.exe'
if (-not (Test-Path $exe)) { $exe = Join-Path $PSScriptRoot 'build\Release\Audinaut.exe' }
if (-not (Test-Path $exe)) { $exe = Join-Path $PSScriptRoot 'build\Audinaut.exe' }
if (-not (Test-Path $exe)) { throw 'Audinaut.exe was not produced by the build.' }
Write-Host "$exe ($([math]::Round((Get-Item $exe).Length / 1MB, 1)) MB)"

# Guard against a stale link (Dec 2026): if MSBuild skipped
# recompiling the app sources, the exe still reports the old
# version even though the build "succeeded" and the smoke test
# passed. Fail loudly instead of shipping the old UI.
$cmakeVersion = (Select-String -Path (Join-Path $PSScriptRoot 'CMakeLists.txt') -Pattern 'project \(Audinaut VERSION ([0-9]+\.[0-9]+\.[0-9]+)\)').Matches.Groups[1].Value
$fileVersion = (Get-Item $exe).VersionInfo.FileVersion
if ($cmakeVersion -and $fileVersion -notlike "$cmakeVersion*") {
    throw "Stale build: exe reports version $fileVersion but CMakeLists.txt says $cmakeVersion. Delete build\Audinaut.dir and rebuild."
}
Write-Host "Version check: exe reports $fileVersion (expected $cmakeVersion)."

Write-Host "`n=== Smoke test ===" -ForegroundColor Cyan
# --smoke-test builds the UI, enumerates devices and quits with 0/1.
& $exe --smoke-test
if ($LASTEXITCODE -ne 0) { throw "Smoke test failed (exit code $LASTEXITCODE)." }
Write-Host 'Smoke test passed.'
Write-Host "App: $exe"
