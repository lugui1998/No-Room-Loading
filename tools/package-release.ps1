[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$build = Join-Path $project 'build'
$staging = Join-Path $build 'vortex-stage'
$archive = Join-Path $build 'NoRoomLoading.zip'

cmake --install $build --config RelWithDebInfo --prefix $staging
if ($LASTEXITCODE) { throw 'Could not stage the release DLL and INI.' }

$files = [ordered]@{
    'SKSE/Plugins/NoRoomLoading.dll' = Join-Path $staging 'SKSE/Plugins/NoRoomLoading.dll'
    'SKSE/Plugins/NoRoomLoading.ini' = Join-Path $staging 'SKSE/Plugins/NoRoomLoading.ini'
    'Docs/NoRoomLoading/LICENSE.txt' = Join-Path $project 'LICENSE'
    'Docs/NoRoomLoading/ThirdParty/CommonLibSSE-NG.txt' = Join-Path $project 'extern/CommonLibSSE-NG/COPYING.txt'
}
$ports = Join-Path $build 'vcpkg_installed/x64-windows-static-md/share'
Get-ChildItem -LiteralPath $ports -Filter copyright -File -Recurse | Sort-Object FullName | ForEach-Object {
    $files["Docs/NoRoomLoading/ThirdParty/$($_.Directory.Name).txt"] = $_.FullName
}

Add-Type -AssemblyName System.IO.Compression.FileSystem
$temporary = Join-Path $build ("NoRoomLoading-{0}.zip" -f [guid]::NewGuid())
try {
    $zip = [IO.Compression.ZipFile]::Open($temporary, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($entry in $files.GetEnumerator()) {
            if ((Get-Item -LiteralPath $entry.Value).Length -eq 0) {
                throw "Cannot package an empty file at $($entry.Value)."
            }
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $entry.Value, $entry.Key)
        }
    } finally {
        $zip.Dispose()
    }
    Move-Item -LiteralPath $temporary -Destination $archive -Force
} finally {
    if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
}
Write-Output $archive
