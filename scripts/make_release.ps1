<#
    Builds the archive for players, dist\RE2-DLSS-v<version>.zip: the installer, the mod files and the short guide.
    dinput8.dll and PDPerfPlugin.dll come from build\ (scripts\build_ref.cmd, scripts\build_plugin.cmd).
    The version is the one in installer\install.ps1 ($ModVersion). -RepoUrl goes into the guide.
#>
param(
    [string]$RepoUrl = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$utf8Bom = New-Object System.Text.UTF8Encoding($true)
$installer = Join-Path $root 'installer\install.ps1'
$version = [regex]::Match([System.IO.File]::ReadAllText($installer), "\`$ModVersion = '([^']+)'").Groups[1].Value
if (-not $version) { throw 'No $ModVersion in installer\install.ps1' }

$name = "RE2-DLSS-v$version"
$dist = Join-Path $root 'dist'
$stage = Join-Path $dist $name
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path (Join-Path $stage 'files') | Out-Null

Copy-Item -LiteralPath "$root\installer\install.ps1", "$root\installer\install.bat", "$root\installer\uninstall.bat" -Destination $stage
Copy-Item -LiteralPath "$root\build\REFramework\bin\REFramework\dinput8.dll", "$root\build\plugin\Release\PDPerfPlugin.dll",
    "$root\plugin\PDPerfPlugin.ini" -Destination (Join-Path $stage 'files')
$guide = [System.IO.File]::ReadAllText("$root\installer\README.txt", [System.Text.Encoding]::UTF8)
$guide = $guide.Replace('{VERSION}', $version).Replace('{REPO_URL}', $(if ($RepoUrl) { $RepoUrl } else { '(страница проекта на GitHub)' }))
[System.IO.File]::WriteAllText((Join-Path $stage 'README.txt'), $guide, $utf8Bom)
foreach ($pair in @(@('LICENSE', 'LICENSE.txt'), @('THIRD_PARTY_NOTICES.md', 'THIRD_PARTY_NOTICES.txt'))) {
    $text = [System.IO.File]::ReadAllText((Join-Path $root $pair[0]), [System.Text.Encoding]::UTF8)
    [System.IO.File]::WriteAllText((Join-Path $stage $pair[1]), $text, $utf8Bom)
}

# Entries with forward slashes, under one top folder
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$zip = Join-Path $dist "$name.zip"
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
$archive = [System.IO.Compression.ZipFile]::Open($zip, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($file in Get-ChildItem -LiteralPath $stage -Recurse -File) {
        $entry = "$name/" + $file.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.FullName, $entry,
            [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
    }
} finally {
    $archive.Dispose()
}
$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash
"$hash  $name.zip" | Set-Content -LiteralPath "$zip.sha256" -Encoding ascii
"$zip ($([math]::Round((Get-Item -LiteralPath $zip).Length / 1MB, 1)) MB), SHA-256 $hash"
Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object { '{0,10}  {1}' -f $_.Length, $_.FullName.Substring($stage.Length + 1) }
