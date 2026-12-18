# Run from PowerShell with Docker in Windows-container mode.
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$out = Join-Path $root 'out/windows-msvc'
New-Item -ItemType Directory -Force -Path $out | Out-Null
docker build -m 4GB -f "$PSScriptRoot/Dockerfile" --target artifacts -t waydisplay-client-msvc $root
if ($LASTEXITCODE) { throw "Windows image build failed" }
$id = docker create waydisplay-client-msvc
if ($LASTEXITCODE) { throw "Cannot create export container" }
try {
    docker cp "${id}:C:/export/." "$out"
    if ($LASTEXITCODE) { throw "Cannot export Windows package" }
} finally {
    docker rm $id | Out-Null
}
& "$out/waydisplay-client.exe" --help
if ($LASTEXITCODE) { throw "Client startup failed" }
Write-Host "Client package in $out"
