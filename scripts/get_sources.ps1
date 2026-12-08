<#
    Downloads the sources the build needs into src\:
      src\REFramework  praydog/REFramework at the commit this mod is based on, with patches\REFramework-re2-dlss.patch
                       applied (the TemporalUpscaler module of the pd-upscaler branch and this mod's changes)
      src\DLSS         the NVIDIA DLSS SDK 310.9.16: headers and the static NGX library the plugin links
    A folder that already exists is left as it is. Needs git (https://git-scm.com/download/win).
    The DLSS SDK comes under NVIDIA's license (src\DLSS\LICENSE.txt), not under this repository's.
#>
param(
    [string]$Git = 'git',
    [string]$REFrameworkUrl = 'https://github.com/praydog/REFramework.git',
    [string]$DlssUrl = 'https://github.com/NVIDIA/DLSS.git'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$refCommit = '898a2848404dd38e103099e07f9bd23300672d5d'
$dlssTag = 'v310.9.16'
$patch = Join-Path $root 'patches\REFramework-re2-dlss.patch'
$localGit = Join-Path $root 'tools\mingit\cmd\git.exe'
if ($Git -eq 'git' -and (Test-Path -LiteralPath $localGit)) { $Git = $localGit }

function Invoke-Git {
    & $Git @args
    if ($LASTEXITCODE -ne 0) { throw "git $($args -join ' ') failed with exit code $LASTEXITCODE" }
}

$ref = Join-Path $root 'src\REFramework'
if (Test-Path -LiteralPath $ref) {
    'src\REFramework exists, left as it is'
} else {
    # No line-end conversion: the patch is made against the files exactly as they are stored in the repository
    Invoke-Git -c core.autocrlf=false clone --filter=blob:none --no-checkout $REFrameworkUrl $ref
    Invoke-Git -C $ref config core.autocrlf false
    Invoke-Git -C $ref checkout -q -b re2-dlss $refCommit
    Invoke-Git -C $ref submodule update --init --recursive
    Invoke-Git -C $ref apply --whitespace=nowarn $patch
    "src\REFramework: REFramework $($refCommit.Substring(0, 7)) with the RE2 DLSS patch"
}

$dlss = Join-Path $root 'src\DLSS'
if (Test-Path -LiteralPath $dlss) {
    'src\DLSS exists, left as it is'
} else {
    Invoke-Git -c core.autocrlf=false clone --depth 1 --branch $dlssTag $DlssUrl $dlss
    "src\DLSS: NVIDIA DLSS SDK $dlssTag"
}
'Next: scripts\build_ref.cmd and scripts\build_plugin.cmd'
