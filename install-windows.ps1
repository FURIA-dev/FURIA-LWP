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
$examples = Join-Path $PSScriptRoot 'examples'
if (Test-Path -LiteralPath $examples) {
    $target = Join-Path $models 'Examples'
    New-Item -ItemType Directory -Force -Path $target | Out-Null
    Get-ChildItem -LiteralPath $examples -Filter '*.points2' | ForEach-Object {
        $dest = Join-Path $target $_.Name
        if (!(Test-Path -LiteralPath $dest)) { [IO.File]::Copy($_.FullName, $dest, $false) }
    }
}
$saver = Join-Path $root 'FURIA-LWP.scr'
if (!(Test-Path -LiteralPath $saver)) { [IO.File]::Copy($exe, $saver, $false) }
Write-Host "Wallpaper: $exe"
Write-Host "Screensaver: $saver. Right-click it and choose Install; keep it beside data/ and models/."
Write-Host "Models folder: $models (extract ships with extract_game_models.exe or convert your own with convert_model.bat)."
