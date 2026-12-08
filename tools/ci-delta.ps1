# Detecta os binários afetados entre uma base e o commit atual. No main, a base é a última
# release completa, de modo que cada ZIP delta é cumulativo e também funciona se alguém pular builds.
$ErrorActionPreference = 'Stop'

function Set-Output([string]$Name, [string]$Value) {
    if ($env:GITHUB_OUTPUT) { Add-Content -LiteralPath $env:GITHUB_OUTPUT -Value "$Name=$Value" }
}
function Add-MultilineOutput([string]$Name, [string[]]$Values) {
    if (-not $env:GITHUB_OUTPUT) { return }
    Add-Content -LiteralPath $env:GITHUB_OUTPUT -Value "$Name<<WACOS_DELTA_EOF"
    foreach ($value in $Values) { Add-Content -LiteralPath $env:GITHUB_OUTPUT -Value $value }
    Add-Content -LiteralPath $env:GITHUB_OUTPUT -Value 'WACOS_DELTA_EOF'
}

$repository = $env:GITHUB_REPOSITORY
$headSha = $env:HEAD_SHA
if (-not $headSha) { $headSha = $env:GITHUB_SHA }
$publish = $env:GITHUB_REF -eq 'refs/heads/main' -and
           ($env:GITHUB_EVENT_NAME -eq 'push' -or ($env:GITHUB_EVENT_NAME -eq 'workflow_dispatch' -and $env:PUBLISH_RELEASE -eq 'true'))
$baseTag = ''
$baseSha = ''
$releaseTag = ''
$archiveName = ''

if ($publish) {
    $headers = @{
        Accept = 'application/vnd.github+json'
        Authorization = "Bearer $env:GITHUB_TOKEN"
        'X-GitHub-Api-Version' = '2022-11-28'
        'User-Agent' = 'WacOS-GitHub-Actions'
    }
    $releases = @()
    $page = 1
    while ($true) {
        $uri = "https://api.github.com/repos/$repository/releases?per_page=100&page=$page"
        $batch = @(Invoke-RestMethod -Method Get -Uri $uri -Headers $headers -TimeoutSec 60)
        $releases += $batch
        if ($batch.Count -lt 100) { break }
        $page++
    }

    $highest = 17
    $baseline = $null
    $baselineNumber = -1
    foreach ($release in $releases) {
        $releaseTagMatch = [regex]::Match([string]$release.tag_name, '^build-(\d+)$')
        if (-not $releaseTagMatch.Success) { continue }
        [long]$number = 0
        if (-not [long]::TryParse($releaseTagMatch.Groups[1].Value, [ref]$number)) {
            throw "Número de build fora do intervalo suportado na release $($release.tag_name)."
        }
        if ($number -gt $highest) { $highest = $number }
        $hasFullZip = -not $release.draft -and -not $release.prerelease -and
                      @($release.assets | Where-Object { $_.name -match '^WacOS-\d{4}-\d{2}-\d{2}\.zip$' }).Count -gt 0
        if ($hasFullZip -and $number -gt $baselineNumber) {
            $baseline = $release
            $baselineNumber = $number
        }
    }
    # Tags também reservados por uma publicação completa ainda em andamento ocupam o número.
    $tagPage = 1
    while ($true) {
        $uri = "https://api.github.com/repos/$repository/tags?per_page=100&page=$tagPage"
        $batch = @(Invoke-RestMethod -Method Get -Uri $uri -Headers $headers -TimeoutSec 60)
        foreach ($tag in $batch) {
            $tagMatch = [regex]::Match([string]$tag.name, '^build-(\d+)$')
            if ($tagMatch.Success) {
                [long]$number = 0
                if (-not [long]::TryParse($tagMatch.Groups[1].Value, [ref]$number)) {
                    throw "Número de build fora do intervalo suportado na tag $($tag.name)."
                }
                if ($number -gt $highest) { $highest = $number }
            }
        }
        if ($batch.Count -lt 100) { break }
        $tagPage++
    }
    if (-not $baseline) { throw 'Não encontrei uma release completa WacOS-AAAA-MM-DD.zip para servir de base ao delta.' }

    $baseTag = [string]$baseline.tag_name
    $baseSha = [string]$baseline.target_commitish
    if ($baseSha -notmatch '^[0-9a-fA-F]{40}$') {
        $commit = Invoke-RestMethod -Method Get -Uri "https://api.github.com/repos/$repository/commits/$baseTag" -Headers $headers -TimeoutSec 60
        $baseSha = [string]$commit.sha
    }
    if ($baseSha -notmatch '^[0-9a-fA-F]{40}$') { throw "Não consegui resolver o commit-base de $baseTag." }

    $releaseTag = "build-$($highest + 1)"
    $archiveName = "WacOS-Delta-$releaseTag.zip"
} else {
    $baseSha = [string]$env:BEFORE_SHA
    if ($baseSha -notmatch '^[0-9a-fA-F]{40}$' -or $baseSha -match '^0+$') {
        $parent = @(& git rev-parse "$headSha^" 2>$null)
        if ($LASTEXITCODE -eq 0 -and $parent.Count -gt 0) { $baseSha = ([string]$parent[0]).Trim() }
        else { $baseSha = $headSha }
    }
}

& git cat-file -e "$baseSha^{commit}" 2>$null
if ($LASTEXITCODE -ne 0) { throw "O commit-base $baseSha não está disponível no checkout." }
& git merge-base --is-ancestor $baseSha $headSha 2>$null
if ($LASTEXITCODE -ne 0) { throw "O commit-base $baseSha não é ancestral de $headSha; não é seguro criar uma atualização cumulativa." }
$changed = & git diff --name-only --no-renames $baseSha $headSha
if ($LASTEXITCODE -ne 0) { throw "Não consegui comparar $baseSha com $headSha." }

$allAppBinaries = @(
    'WacOSShell.exe', 'WacOSFinder.exe', 'WacOSSettings.exe', 'WacOSActivityMonitor.exe', 'WacOSTerminal.exe',
    'WacOSCalculator.exe', 'WacOSNotes.exe', 'WacOSScreenshot.exe', 'WacOSPreview.exe', 'WacOSReminders.exe',
    'WacOSCalendar.exe', 'WacOSTextEdit.exe', 'WacOSClock.exe', 'WacOSWeather.exe', 'WacOSContacts.exe',
    'WacOSPhotos.exe', 'WacOSTimeMachine.exe', 'WacOSMusic.exe', 'WacOSQuickTime.exe', 'WacOSForceQuit.exe',
    'WacOSTitleBars.exe'
)
$allBuildBinaries = @($allAppBinaries) + @(
    'WacOSSetup.exe', 'WacOSWindow.dll', 'WacOSWindow32.dll', 'WacOSGancho.dll', 'WacOSGancho32.dll', 'DialogoMac.dll'
)
$contextMenuBinaries = @(
    'WacOSShell.exe', 'WacOSFinder.exe', 'WacOSSettings.exe', 'WacOSActivityMonitor.exe', 'WacOSTerminal.exe',
    'WacOSCalculator.exe', 'WacOSNotes.exe', 'WacOSScreenshot.exe', 'WacOSTextEdit.exe'
)
$binaries = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$extraFiles = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
function Add-Binaries([string[]]$Names) { foreach ($name in $Names) { [void]$script:binaries.Add($name) } }
function Add-Extra([string]$Path) { [void]$script:extraFiles.Add($Path.Replace('\', '/')) }

$runtimeTools = @(
    'tools/atualizar-github.ps1', 'tools/icones-sistema.ps1', 'tools/icones-sistema-extra.ps1',
    'tools/dialogo-desligar.ps1', 'tools/musica-registrar.ps1', 'tools/quicktime-registrar.ps1',
    'tools/baixar-apple.ps1'
)
foreach ($rawPath in $changed) {
    $path = ([string]$rawPath).Replace('\', '/')
    if (-not $path) { continue }

    if ($path -eq 'build.cmd' -or $path -eq 'tools/recursos.ps1') {
        Add-Binaries $allBuildBinaries
    } elseif ($path -match '^src/comum/') {
        # Common headers are also used by the setup UI and the 32/64-bit window-frame DLLs.
        Add-Binaries $allBuildBinaries
    } elseif ($path -match '^icones/sequoia/') {
        # resources.ps1 embeds these app icons into the executables; icones/ is also packaged as runtime data below.
        Add-Binaries $allAppBinaries
    } elseif ($path -eq 'docs/logo-256.png') {
        Add-Binaries @('WacOSSetup.exe')
    } elseif ($path -match '^src/menu/') {
        Add-Binaries $contextMenuBinaries
    } elseif ($path -match '^src/finder/') {
        Add-Binaries @('WacOSFinder.exe', 'WacOSSettings.exe', 'WacOSActivityMonitor.exe', 'WacOSNotes.exe')
    } elseif ($path -match '^src/shell/') {
        Add-Binaries @('WacOSShell.exe')
        if ($path -match '^src/shell/(janelas\.cpp|shell\.h)$') { Add-Binaries @('WacOSTitleBars.exe') }
    } elseif ($path -match '^src/ajustes/') {
        Add-Binaries @('WacOSSettings.exe')
    } elseif ($path -match '^src/setup/') {
        Add-Binaries @('WacOSSetup.exe')
    } elseif ($path -match '^src/janelas/') {
        Add-Binaries @('WacOSWindow.dll', 'WacOSWindow32.dll', 'WacOSGancho.dll', 'WacOSGancho32.dll')
    } elseif ($path -match '^src/dialogo/') {
        Add-Binaries @('DialogoMac.dll')
    } elseif ($path -match '^src/monitor/') {
        Add-Binaries @('WacOSActivityMonitor.exe')
    } elseif ($path -match '^src/terminal/') {
        Add-Binaries @('WacOSTerminal.exe')
    } elseif ($path -match '^src/calculadora/') {
        Add-Binaries @('WacOSCalculator.exe')
    } elseif ($path -match '^src/notas/') {
        Add-Binaries @('WacOSNotes.exe')
    } elseif ($path -match '^src/captura/') {
        Add-Binaries @('WacOSScreenshot.exe')
    } elseif ($path -match '^src/preview/') {
        Add-Binaries @('WacOSPreview.exe')
    } elseif ($path -match '^src/lembretes/') {
        Add-Binaries @('WacOSReminders.exe')
    } elseif ($path -match '^src/calendario/') {
        Add-Binaries @('WacOSCalendar.exe')
    } elseif ($path -match '^src/textedit/') {
        Add-Binaries @('WacOSTextEdit.exe')
    } elseif ($path -match '^src/relogio/') {
        Add-Binaries @('WacOSClock.exe')
    } elseif ($path -match '^src/clima/') {
        Add-Binaries @('WacOSWeather.exe')
    } elseif ($path -match '^src/contatos/') {
        Add-Binaries @('WacOSContacts.exe')
    } elseif ($path -match '^src/fotos/') {
        Add-Binaries @('WacOSPhotos.exe')
    } elseif ($path -match '^src/timemachine/') {
        Add-Binaries @('WacOSTimeMachine.exe')
    } elseif ($path -match '^src/musica/') {
        Add-Binaries @('WacOSMusic.exe')
    } elseif ($path -match '^src/quicktime/') {
        Add-Binaries @('WacOSQuickTime.exe')
    } elseif ($path -match '^src/forcar/') {
        Add-Binaries @('WacOSForceQuit.exe')
    } elseif ($path -match '^src/titulos/') {
        Add-Binaries @('WacOSTitleBars.exe')
    } elseif ($path -match '^src/') {
        # A nova fonte ainda não tem um alvo específico; inclui todos para não publicar um delta incompleto.
        Add-Binaries $allBuildBinaries
    }

    if ($path -match '^(icones|sons)/' -or $path -match '^cursor/Leopard/') { Add-Extra $path }
    if ($path -in $runtimeTools) { Add-Extra $path }
    if ($path -match '^instalador/.+' -and $path -notmatch '^instalador/README\.txt$') { Add-Extra $path }
}

$binaryList = @($binaries | Sort-Object)
$extraList = @($extraFiles | Sort-Object)
$shouldRelease = $publish -and ($binaryList.Count -gt 0 -or $extraList.Count -gt 0)
$binaryPaths = @($binaryList | ForEach-Object { "bin/$_" })
if ($binaryList.Count -gt 0) { $binaryPaths += 'bin/versao.txt' }

Set-Output 'publish' ([string]$publish).ToLowerInvariant()
Set-Output 'should_release' ([string]$shouldRelease).ToLowerInvariant()
Set-Output 'has_binaries' ([string]($binaryList.Count -gt 0)).ToLowerInvariant()
Set-Output 'base_tag' $baseTag
Set-Output 'base_sha' $baseSha
Set-Output 'release_tag' $releaseTag
Set-Output 'archive_name' $archiveName
$binaryJson = if ($binaryList.Count) { ConvertTo-Json -InputObject ([string[]]$binaryList) -Compress } else { '[]' }
$extraJson = if ($extraList.Count) { ConvertTo-Json -InputObject ([string[]]$extraList) -Compress } else { '[]' }
Set-Output 'binaries_json' $binaryJson
Set-Output 'extra_files_json' $extraJson
Add-MultilineOutput 'artifact_paths' $binaryPaths

Write-Host "Base: $baseTag $baseSha"
Write-Host ("Alvos binários: " + $(if ($binaryList.Count) { $binaryList -join ', ' } else { '(nenhum)' }))
Write-Host ("Arquivos auxiliares: " + $(if ($extraList.Count) { $extraList -join ', ' } else { '(nenhum)' }))
if ($publish -and -not $shouldRelease) { Write-Host 'Sem binários/arquivos de runtime alterados; a release delta foi ignorada.' }
