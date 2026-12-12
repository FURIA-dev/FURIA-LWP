param([switch]$SkipModels)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$exe = Join-Path $root 'furia-lwp.exe'
if (!(Test-Path -LiteralPath $exe)) {
    $root = Join-Path $root 'build'
    $exe = Join-Path $root 'furia-lwp.exe'
}
if (!(Test-Path -LiteralPath $exe)) { throw 'Build first with bash tools/build.sh, or run this from the extracted release.' }
$models = Join-Path $root 'models'
New-Item -ItemType Directory -Force -Path $models | Out-Null
# Examples keep setup useful when Internet Archive is unavailable.
$examples = Join-Path $PSScriptRoot 'examples'
if (Test-Path -LiteralPath $examples) {
    $target = Join-Path $models 'Examples'
    New-Item -ItemType Directory -Force -Path $target | Out-Null
    Get-ChildItem -LiteralPath $examples -Filter '*.points2' | ForEach-Object {
        $dest = Join-Path $target $_.Name
        if (!(Test-Path -LiteralPath $dest)) { [IO.File]::Copy($_.FullName, $dest, $false) }
    }
}
if (!$SkipModels) {
    $temp = Join-Path ([IO.Path]::GetTempPath()) ('furia-models-' + [Guid]::NewGuid())
    New-Item -ItemType Directory -Path $temp | Out-Null
    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $archive = Join-Path $temp 'models.zip'
        Invoke-WebRequest -UseBasicParsing -TimeoutSec 180 -Uri 'https://archive.org/download/futuristicshipmodels/futuristic%20ship%20models.zip' -OutFile $archive
        if ((Get-Item -LiteralPath $archive).Length -ne 51721045 -or
            (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne 'DA239C1B54ADFF669BA8FA2B5856C43C3346E99401965BB397EFD971E17A9A47') {
            throw 'Model archive verification failed'
        }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $zip = [IO.Compression.ZipFile]::OpenRead($archive)
        try {
            $entries = @($zip.Entries | Where-Object { $_.FullName.EndsWith('.points2', [StringComparison]::OrdinalIgnoreCase) })
            if ($entries.Count -ne 102) { throw 'Unexpected model count' }
            $base = [IO.Path]::GetFullPath($models) + [IO.Path]::DirectorySeparatorChar
            foreach ($entry in $entries) {
                $dest = [IO.Path]::GetFullPath((Join-Path $models $entry.FullName))
                if (!$dest.StartsWith($base, [StringComparison]::OrdinalIgnoreCase)) { throw 'Unsafe archive path' }
                $dir = [IO.Path]::GetDirectoryName($dest)
                # Do not traverse junctions or symlinks in an existing model folder.
                $ancestor = $dir
                while ($ancestor -and $ancestor.Length -ge $models.Length) {
                    if ((Test-Path -LiteralPath $ancestor) -and ((Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
                        throw 'Model destination contains a junction or symbolic link'
                    }
                    $ancestor = [IO.Path]::GetDirectoryName($ancestor)
                }
                New-Item -ItemType Directory -Force -Path $dir | Out-Null
                if (!(Test-Path -LiteralPath $dest)) {
                    $part = Join-Path $dir ('.furia-' + [Guid]::NewGuid())
                    try {
                        [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $part, $false)
                        [IO.File]::Move($part, $dest)
                    } finally { if (Test-Path -LiteralPath $part) { Remove-Item -LiteralPath $part } }
                }
            }
        } finally { $zip.Dispose() }
        Write-Host 'Internet Archive models installed; existing files preserved.'
    } catch {
        Write-Warning "Model download unavailable: $_. Examples remain available. Add .points2 folders to $models; see docs/SETUP.md."
    } finally { Remove-Item -LiteralPath $temp -Recurse -Force }
}
$saver = Join-Path $root 'FURIA-LWP.scr'
if (!(Test-Path -LiteralPath $saver)) { [IO.File]::Copy($exe, $saver, $false) }
Write-Host "Wallpaper: $exe"
Write-Host "Screensaver: $saver. Right-click it and choose Install; keep it beside data/ and models/."
