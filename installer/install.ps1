<#
    RE2 DLSS: установка, обновление и удаление мода DLSS для Resident Evil 2
    (Steam, версия с трассировкой лучей, DirectX 12).

    Обычный запуск: двойной щелчок по install.bat (установка или обновление)
    или по uninstall.bat (удаление).

    Параметры для опытных (powershell -ExecutionPolicy Bypass -File install.ps1 ...):
      -GamePath "<папка игры>"   если установщик не нашёл игру сам
      -Uninstall                 удалить мод и вернуть файлы, которые были до него
      -NoDownload                не скачивать nvngx_dlss.dll (положите его в папку игры сами)
      -Yes                       не задавать вопросов, на всё отвечать «да»
#>
param(
    [string]$GamePath,
    [switch]$Uninstall,
    [switch]$NoDownload,
    [switch]$Yes,
    [switch]$NoPause,
    # For testing the installer: a Steam folder to search instead of the real one, another source of nvngx_dlss.dll
    [string]$SteamRoot,
    [string]$DlssSource = 'https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$ModName = 'RE2 DLSS'
$ModVersion = '1.0.0'
$AppId = '883710'
$Here = Split-Path -Parent $PSCommandPath
$Files = Join-Path $Here 'files'
$ModFiles = @('dinput8.dll', 'PDPerfPlugin.dll', 'PDPerfPlugin.ini')
# Files whose state before the first installation the backup records
$TrackedFiles = $ModFiles + 'nvngx_dlss.dll'
$BackupName = 'RE2-DLSS-backup'
# NVIDIA DLSS 310.9.16, lib/Windows_x86_64/rel/nvngx_dlss.dll of github.com/NVIDIA/DLSS
$DlssVersion = [version]'310.9.16.0'
$DlssSize = 58956912
$DlssSha256 = 'D00B5B0AB29C3CA101B70C3A5ECB3A01B7EF33766A3383A28A18623083E6123E'

$script:failed = $false
$script:elevated = $false

function Say([string]$text, [string]$color = 'Gray') { Write-Host $text -ForegroundColor $color }
function Ok([string]$text) { Say "  [OK] $text" 'Green' }
function Warn([string]$text) { Say "  [!]  $text" 'Yellow' }
function Fail([string]$text) { throw $text }

function Ask([string]$question) {
    if ($Yes) { return $true }
    $answer = (Read-Host "$question [Д/н]").Trim().ToLower()
    return ($answer -eq '' -or $answer -in @('д', 'да', 'y', 'yes'))
}

function Get-Hash([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }

function Get-FileVersion([string]$path) {
    $v = (Get-Item -LiteralPath $path).VersionInfo
    return [version]::new($v.FileMajorPart, $v.FileMinorPart, $v.FileBuildPart, $v.FilePrivatePart)
}

# ---------------------------------------------------------------------------------------------
# Finding the game
# ---------------------------------------------------------------------------------------------

function Get-SteamRoots {
    if ($SteamRoot) { return @($SteamRoot) }
    $roots = @()
    foreach ($key in 'HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam') {
        try {
            $item = Get-ItemProperty -Path $key -ErrorAction Stop
            foreach ($name in 'SteamPath', 'InstallPath') {
                if ($item.$name) { $roots += ($item.$name -replace '/', '\') }
            }
        } catch { }
    }
    $roots += Join-Path ${env:ProgramFiles(x86)} 'Steam'
    return $roots | Where-Object { $_ -and (Test-Path -LiteralPath $_) } |
        ForEach-Object { (Resolve-Path -LiteralPath $_).Path.TrimEnd('\') } | Select-Object -Unique
}

# The Steam folder itself and every library listed in steamapps\libraryfolders.vdf (old and new format)
function Get-SteamLibraries([string]$root) {
    $libraries = @($root)
    $vdf = Join-Path $root 'steamapps\libraryfolders.vdf'
    if (Test-Path -LiteralPath $vdf) {
        $text = Get-Content -LiteralPath $vdf -Raw
        foreach ($m in [regex]::Matches($text, '"(?:path|\d+)"\s+"([A-Za-z]:[^"]*)"')) {
            $libraries += ($m.Groups[1].Value -replace '\\\\', '\')
        }
    }
    return $libraries | Select-Object -Unique
}

function Find-Game {
    foreach ($root in Get-SteamRoots) {
        foreach ($library in Get-SteamLibraries $root) {
            $acf = Join-Path $library "steamapps\appmanifest_$AppId.acf"
            if (-not (Test-Path -LiteralPath $acf)) { continue }
            $dir = [regex]::Match((Get-Content -LiteralPath $acf -Raw), '"installdir"\s+"([^"]+)"').Groups[1].Value
            if (-not $dir) { continue }
            $path = Join-Path $library "steamapps\common\$dir"
            if (Test-Path -LiteralPath (Join-Path $path 're2.exe')) { return $path }
        }
    }
    return $null
}

function Select-GameFolder {
    Say 'Не удалось найти игру автоматически. Укажите папку, в которой лежит re2.exe.' 'Yellow'
    if ($Yes) { return $null }
    try {
        Add-Type -AssemblyName System.Windows.Forms
        $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
        $dialog.Description = 'Папка Resident Evil 2 (в ней лежит re2.exe)'
        $dialog.ShowNewFolderButton = $false
        $owner = New-Object System.Windows.Forms.Form -Property @{ TopMost = $true }
        if ($dialog.ShowDialog($owner) -eq [System.Windows.Forms.DialogResult]::OK) { return $dialog.SelectedPath }
        return $null
    } catch {
        return (Read-Host 'Вставьте путь к папке игры').Trim().Trim('"')
    }
}

function Resolve-Game {
    $path = $GamePath
    if (-not $path) { $path = Find-Game }
    if (-not $path) { $path = Select-GameFolder }
    if (-not $path) { Fail 'Папка игры не указана.' }
    $path = $path.Trim().Trim('"').TrimEnd('\')
    if (-not (Test-Path -LiteralPath (Join-Path $path 're2.exe'))) {
        Fail "В папке «$path» нет re2.exe: это не папка Resident Evil 2."
    }
    return (Resolve-Path -LiteralPath $path).Path.TrimEnd('\')
}

# ---------------------------------------------------------------------------------------------
# Checks
# ---------------------------------------------------------------------------------------------

function Test-GameRunning([string]$game) {
    foreach ($p in @(Get-Process -Name re2 -ErrorAction SilentlyContinue)) {
        $exe = $null
        try { $exe = $p.Path } catch { }
        if ($exe -eq $null -or $exe.StartsWith($game + '\', [System.StringComparison]::OrdinalIgnoreCase)) { return $true }
    }
    return $false
}

function Test-Writable([string]$dir) {
    $probe = Join-Path $dir ('re2dlss_write_test_' + [guid]::NewGuid().ToString('N') + '.tmp')
    try {
        [System.IO.File]::WriteAllText($probe, 'test')
        Remove-Item -LiteralPath $probe -Force
        return $true
    } catch { return $false }
}

function Test-Admin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$identity).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Restart-Elevated([string]$game) {
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"", '-GamePath', "`"$game`"")
    if ($Uninstall) { $argList += '-Uninstall' }
    if ($NoDownload) { $argList += '-NoDownload' }
    if ($Yes) { $argList += '-Yes' }
    Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $argList
}

# The Steam beta branch of the game, if one is selected ("dx11_non-rt" is the old version without ray tracing)
function Get-BetaBranch([string]$game) {
    $acf = Join-Path (Split-Path (Split-Path $game -Parent) -Parent) "appmanifest_$AppId.acf"
    if (-not (Test-Path -LiteralPath $acf)) { return $null }
    $m = [regex]::Match((Get-Content -LiteralPath $acf -Raw), '"BetaKey"\s+"([^"]*)"')
    if ($m.Success -and $m.Groups[1].Value) { return $m.Groups[1].Value }
    return $null
}

# $true or $false from the game's re2_config.ini, $null when the file does not say
function Test-DirectX12([string]$game) {
    $ini = Join-Path $game 're2_config.ini'
    if (-not (Test-Path -LiteralPath $ini)) { return $null }
    $m = [regex]::Match((Get-Content -LiteralPath $ini -Raw), '(?m)^TargetPlatform=(\S+)')
    if (-not $m.Success) { return $null }
    return ($m.Groups[1].Value -eq 'DirectX12')
}

function Show-Gpu {
    try {
        $names = @(Get-CimInstance -ClassName Win32_VideoController -ErrorAction Stop | ForEach-Object { $_.Name })
    } catch { return }
    $rtx = @($names | Where-Object { $_ -match 'NVIDIA' -and $_ -match 'RTX' })
    if ($rtx.Count -gt 0) {
        Ok ('Видеокарта: ' + ($rtx -join ', '))
    } else {
        Warn ('DLSS работает только на видеокартах NVIDIA GeForce RTX. Найдено: ' + ($names -join ', '))
    }
}

# ---------------------------------------------------------------------------------------------
# Installation
# ---------------------------------------------------------------------------------------------

function Test-SameFile([string]$a, [string]$b) {
    return (Test-Path -LiteralPath $a) -and (Test-Path -LiteralPath $b) -and ((Get-Hash $a) -eq (Get-Hash $b))
}

# Saves the files the mod replaces, once: an update must not overwrite the originals with the mod's own files
function Save-Backup([string]$game) {
    $backup = Join-Path $game $BackupName
    $manifest = Join-Path $backup 'manifest.txt'
    if (Test-Path -LiteralPath $manifest) {
        Ok "Резервная копия от первой установки уже есть: $BackupName"
        return
    }
    New-Item -ItemType Directory -Force -Path $backup | Out-Null
    $lines = @("# $ModName ${ModVersion}: the game folder before the first installation",
               '# present = saved here and put back on uninstall; absent = deleted on uninstall')
    $saved = @()
    foreach ($name in $TrackedFiles) {
        $target = Join-Path $game $name
        # A file that already is this mod's (a manual installation) is not an original
        if ((Test-Path -LiteralPath $target) -and -not (Test-SameFile $target (Join-Path $Files $name))) {
            Copy-Item -LiteralPath $target -Destination (Join-Path $backup $name) -Force
            $lines += "present $name"
            $saved += $name
        } else {
            $lines += "absent $name"
        }
    }
    Set-Content -LiteralPath $manifest -Value $lines -Encoding UTF8
    if ($saved.Count -gt 0) {
        Ok ("Резервная копия прежних файлов ($($saved -join ', ')): $BackupName")
    } else {
        Ok "Резервная копия: заменять нечего, $BackupName запомнит, что удалить при удалении мода"
    }
}

function Install-ModFiles([string]$game) {
    foreach ($name in $ModFiles) {
        $source = Join-Path $Files $name
        if (-not (Test-Path -LiteralPath $source)) {
            Fail "Нет файла files\$name. Распакуйте архив целиком и запустите install.bat из распакованной папки."
        }
    }
    foreach ($name in $ModFiles) {
        $source = Join-Path $Files $name
        $target = Join-Path $game $name
        # The user's DLSS settings survive an update; an ini of another mod (no [DLSS] section) is replaced
        if ($name -eq 'PDPerfPlugin.ini' -and (Test-Path -LiteralPath $target) -and
            ((Get-Content -LiteralPath $target -Raw) -match '(?m)^\[DLSS\]')) {
            Ok "$name оставлен (ваши настройки)"
            continue
        }
        Copy-Item -LiteralPath $source -Destination $target -Force
        Ok $name
    }
}

function Install-DlssRuntime([string]$game) {
    $target = Join-Path $game 'nvngx_dlss.dll'
    if (Test-Path -LiteralPath $target) {
        $have = Get-FileVersion $target
        if ($have -ge $DlssVersion) {
            Ok "nvngx_dlss.dll $have уже есть"
            return
        }
        Warn "nvngx_dlss.dll $have старее нужной версии $DlssVersion"
    }
    $bundled = Join-Path $Files 'nvngx_dlss.dll'
    if (Test-Path -LiteralPath $bundled) {
        Copy-Item -LiteralPath $bundled -Destination $target -Force
        Ok "nvngx_dlss.dll $(Get-FileVersion $target)"
        return
    }
    $manual = "Скачайте его сами: $DlssSource и положите в папку игры."
    if ($NoDownload) {
        Warn "nvngx_dlss.dll не скачан (-NoDownload). $manual"
        return
    }
    if (-not (Ask "Скачать nvngx_dlss.dll $DlssVersion (56 МБ) с официального GitHub NVIDIA?")) {
        Warn "Без nvngx_dlss.dll DLSS не заработает. $manual"
        return
    }
    $temp = Join-Path ([System.IO.Path]::GetTempPath()) ('nvngx_dlss_' + [guid]::NewGuid().ToString('N') + '.dll')
    try {
        Say "  Скачиваю $DlssSource ..."
        if (Test-Path -LiteralPath $DlssSource) {
            Copy-Item -LiteralPath $DlssSource -Destination $temp
        } else {
            [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
            Invoke-WebRequest -Uri $DlssSource -OutFile $temp -UseBasicParsing
        }
        $size = (Get-Item -LiteralPath $temp).Length
        $hash = Get-Hash $temp
        if ($size -ne $DlssSize -or $hash -ne $DlssSha256) {
            Fail "Скачанный nvngx_dlss.dll не совпадает с файлом NVIDIA (размер $size, SHA-256 $hash), он не установлен. $manual"
        }
        $signature = Get-AuthenticodeSignature -LiteralPath $temp
        $signer = if ($signature.SignerCertificate) { $signature.SignerCertificate.GetNameInfo('SimpleName', $false) } else { 'нет' }
        Copy-Item -LiteralPath $temp -Destination $target -Force
        Ok "nvngx_dlss.dll ${DlssVersion}: SHA-256 совпадает с файлом NVIDIA, подпись: $signer ($($signature.Status))"
    } finally {
        Remove-Item -LiteralPath $temp -Force -ErrorAction SilentlyContinue
    }
}

function Install-Mod([string]$game) {
    $beta = Get-BetaBranch $game
    if ($beta -eq 'dx11_non-rt') {
        Fail ('В Steam выбрана старая версия игры без трассировки лучей (бета-ветка dx11_non-rt). Мод работает только ' +
              'с основной версией: Steam -> свойства игры -> Бета-версии -> «Нет», дождитесь обновления и запустите установщик снова.')
    } elseif ($beta) {
        Warn "В Steam выбрана бета-ветка «$beta». Мод проверен на основной версии игры."
    }
    $dx12 = Test-DirectX12 $game
    if ($dx12 -eq $true) {
        Ok 'Игра настроена на DirectX 12'
    } elseif ($dx12 -eq $false) {
        Warn 'Игра настроена на DirectX 11. DLSS работает только в DirectX 12: включите его в настройках графики игры и перезапустите её.'
    } else {
        Warn 'Не удалось узнать режим DirectX. Проверьте в настройках графики игры, что выбран DirectX 12.'
    }
    Show-Gpu
    if (Test-Path -LiteralPath (Join-Path $game 'OptiScaler.ini')) {
        Warn 'Найден OptiScaler. Он тоже подменяет апскейлер; вместе с этим модом его лучше убрать.'
    }
    $feed = Join-Path $game 'dlss5-feed.cfg'
    if ((Test-Path -LiteralPath $feed) -and ([System.IO.File]::ReadAllText($feed) -match '(?m)^\s*enabled\s*=\s*1\b')) {
        Warn 'Включён DLSS5 feed. С этим модом DLSS 5 работает от DLSS игры, отдельный проход feed не нужен:'
        Say '       откройте dlss5-feed.cfg в папке игры и поставьте enabled=0.' 'Yellow'
    }
    Save-Backup $game
    Install-ModFiles $game
    Install-DlssRuntime $game
    Say ''
    Say 'Готово! Запустите игру и нажмите Insert: откроется меню REFramework,' 'Green'
    Say 'в нём раздел «DLSS: качество картинки» (режим, модель, резкость).' 'Green'
    Say 'Удалить мод: uninstall.bat из этой же папки.' 'Green'
}

# ---------------------------------------------------------------------------------------------
# Removal
# ---------------------------------------------------------------------------------------------

function Remove-Mod([string]$game) {
    $backup = Join-Path $game $BackupName
    $manifest = Join-Path $backup 'manifest.txt'
    if (Test-Path -LiteralPath $manifest) {
        foreach ($line in Get-Content -LiteralPath $manifest) {
            $m = [regex]::Match($line, '^(present|absent) (.+)$')
            if (-not $m.Success) { continue }
            $name = $m.Groups[2].Value
            $target = Join-Path $game $name
            if ($m.Groups[1].Value -eq 'present') {
                Copy-Item -LiteralPath (Join-Path $backup $name) -Destination $target -Force
                Ok "${name}: возвращён прежний файл"
            } elseif (Test-Path -LiteralPath $target) {
                Remove-Item -LiteralPath $target -Force
                Ok "$name удалён"
            }
        }
        Remove-Item -LiteralPath $backup -Recurse -Force
        Ok "Резервная копия $BackupName использована и удалена"
    } else {
        Warn 'Резервной копии нет (мод ставили вручную?): удаляю только файлы этого мода.'
        foreach ($name in 'dinput8.dll', 'PDPerfPlugin.dll') {
            $target = Join-Path $game $name
            if (Test-SameFile $target (Join-Path $Files $name)) {
                Remove-Item -LiteralPath $target -Force
                Ok "$name удалён"
            } elseif (Test-Path -LiteralPath $target) {
                Warn "$name не из этой версии мода, оставлен"
            }
        }
        $ini = Join-Path $game 'PDPerfPlugin.ini'
        if ((Test-Path -LiteralPath $ini) -and ((Get-Content -LiteralPath $ini -Raw) -match '(?m)^\[DLSS\]')) {
            Remove-Item -LiteralPath $ini -Force
            Ok 'PDPerfPlugin.ini удалён'
        }
        Warn 'nvngx_dlss.dll оставлен: игре он не мешает, удалите вручную, если он не нужен.'
    }
    $log = Join-Path $game 'PDPerfPlugin_DLSS.log'
    if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }
    Say ''
    Say 'Мод удалён. Настройки и логи REFramework (re2_fw_config.txt, папка reframework) оставлены.' 'Green'
}

# ---------------------------------------------------------------------------------------------

try {
    Say "$ModName ${ModVersion}: $(if ($Uninstall) { 'удаление' } else { 'установка' })" 'Cyan'
    Say ''
    $game = Resolve-Game
    Ok "Папка игры: $game"
    if (Test-GameRunning $game) { Fail 'Игра запущена. Закройте Resident Evil 2 и запустите установщик снова.' }
    if (-not (Test-Writable $game)) {
        if (-not (Test-Admin)) {
            Say 'Для записи в папку игры нужны права администратора: открываю установщик от имени администратора.' 'Yellow'
            Restart-Elevated $game
            $script:elevated = $true
            return
        }
        Fail "Нет доступа на запись в папку игры: $game"
    }
    if ($Uninstall) { Remove-Mod $game } else { Install-Mod $game }
} catch {
    Say ''
    Say "ОШИБКА: $($_.Exception.Message)" 'Red'
    $script:failed = $true
} finally {
    if (-not $NoPause -and -not $script:elevated) {
        Say ''
        Read-Host 'Нажмите Enter, чтобы закрыть окно' | Out-Null
    }
}
if ($script:failed) { exit 1 }
