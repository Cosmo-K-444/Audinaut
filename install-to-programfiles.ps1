# Audinaut install script (Windows): copies the built exe into
# C:\Program Files\Audinaut. Run elevated from the Audinaut source
# folder after building. Stops the running Audinaut first so the
# exe can be overwritten, then writes INSTALL_OK.
$ErrorActionPreference = 'Stop'
$audinautDir = $PSScriptRoot
$exeSrc = Join-Path $audinautDir 'build\Audinaut_artefacts\Release\Audinaut.exe'
$dstDir = 'C:\Program Files\Audinaut'
if (-not (Test-Path $exeSrc)) { throw "Built exe not found: $exeSrc" }
Get-Process Audinaut -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 2
if (-not (Test-Path $dstDir)) { New-Item -ItemType Directory -Path $dstDir -Force | Out-Null }
Copy-Item $exeSrc (Join-Path $dstDir 'Audinaut.exe') -Force
Copy-Item (Join-Path $audinautDir 'README.md') (Join-Path $dstDir 'README.md') -Force
Copy-Item (Join-Path $audinautDir 'LICENSE') (Join-Path $dstDir 'LICENSE') -Force
Set-Content -Path (Join-Path $audinautDir 'install.log') -Value 'INSTALL_OK' -Encoding ascii
Write-Output 'INSTALL_OK'
