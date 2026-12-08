[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$vcpkgRevision = '00c5775211f45cd08b37fce0484b4cb940e422ab'
$commonLibRevision = '786b514953853a9a75bd8fe990d1e6b977d7809d'
$vcpkgRoot = Join-Path $project 'vcpkg'
$commonLibRoot = Join-Path $project 'extern/CommonLibSSE-NG'

function Get-SourceArchive([string]$url, [string]$archive, [string]$source, [string]$destination) {
    Invoke-WebRequest -Uri $url -OutFile $archive
    & tar.exe -xf $archive -C $project
    if ($LASTEXITCODE) { throw "Failed to extract $archive" }
    Move-Item -LiteralPath (Join-Path $project $source) -Destination $destination
    Remove-Item -LiteralPath $archive
}

if (-not (Test-Path (Join-Path $vcpkgRoot '.vcpkg-root'))) {
    Get-SourceArchive "https://github.com/microsoft/vcpkg/archive/$vcpkgRevision.zip" `
        (Join-Path $project 'vcpkg-source.zip') "vcpkg-$vcpkgRevision" $vcpkgRoot
}
if (-not (Test-Path (Join-Path $vcpkgRoot 'vcpkg.exe'))) {
    & (Join-Path $vcpkgRoot 'bootstrap-vcpkg.bat') -disableMetrics
    if ($LASTEXITCODE) { throw 'vcpkg bootstrap failed' }
}
if (-not (Test-Path (Join-Path $commonLibRoot 'CMakeLists.txt'))) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $commonLibRoot) | Out-Null
    Get-SourceArchive "https://github.com/alandtse/CommonLibVR/archive/$commonLibRevision.zip" `
        (Join-Path $project 'commonlib.zip') "CommonLibSSE-NG-$commonLibRevision" $commonLibRoot
}
$cache = Join-Path $project 'vcpkg-cache'
$env:VCPKG_DOWNLOADS = Join-Path $cache 'downloads'
$env:VCPKG_DEFAULT_BINARY_CACHE = Join-Path $cache 'binary'
$registry = Join-Path $cache 'registries'
New-Item -ItemType Directory -Force -Path $registry, $env:VCPKG_DOWNLOADS, $env:VCPKG_DEFAULT_BINARY_CACHE | Out-Null
Push-Location $project
try {
    & cmake --preset vs2022 "-DVCPKG_INSTALL_OPTIONS=--x-registries-cache=$registry"
    if ($LASTEXITCODE) { throw 'CMake configuration failed' }
} finally {
    Pop-Location
}

