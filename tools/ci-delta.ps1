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
    # Classify release assets with jq before PowerShell consumes the paginated API response,
    # so the full-package baseline test operates on a simple, fixed-width row.
    $releaseRows = @(& gh api --paginate "repos/$repository/releases?per_page=100" --jq '.[] | [.tag_name, (.draft | tostring), (.prerelease | tostring), (.target_commitish // ""), (any(.assets[]?; .name | test("^WacOS-[0-9]{4}-[0-9]{2}-[0-9]{2}[.]zip$")) | tostring)] | @tsv')
    if ($LASTEXITCODE -ne 0) { throw 'Não consegui listar as releases para encontrar o pacote completo de base.' }

    $highest = 17
    $baseline = $null
    $baselineNumber = -1
    foreach ($row in $releaseRows) {
        $fields = [string]$row -split "`t", 5
        if ($fields.Count -ne 5) { throw "Resposta de release inesperada ao procurar a base: $row" }
        $releaseTag = [string]$fields[0]
        $releaseTagMatch = [regex]::Match($releaseTag, '^build-(\d+)$')
        if (-not $releaseTagMatch.Success) { continue }
        [long]$number = 0
        if (-not [long]::TryParse($releaseTagMatch.Groups[1].Value, [ref]$number)) {
            throw "Número de build fora do intervalo suportado na release $releaseTag."
        }
        if ($number -gt $highest) { $highest = $number }
        $hasFullZip = $fields[1] -eq 'false' -and $fields[2] -eq 'false' -and $fields[4] -eq 'true'
        if ($hasFullZip -and $number -gt $baselineNumber) {
            $baseline = [pscustomobject]@{ tag_name = $releaseTag; target_commitish = [string]$fields[3] }
            $baselineNumber = $number
        }
    }
    # Tags também reservados por uma publicação completa ainda em andamento ocupam o número.
    $tagNames = @(& gh api --paginate "repos/$repository/tags?per_page=100" --jq '.[].name')
    if ($LASTEXITCODE -ne 0) { throw 'Não consegui listar as tags para escolher a próxima versão delta.' }
    foreach ($tagName in $tagNames) {
        $tagMatch = [regex]::Match([string]$tagName, '^build-(\d+)$')
        if ($tagMatch.Success) {
            [long]$number = 0
            if (-not [long]::TryParse($tagMatch.Groups[1].Value, [ref]$number)) {
                throw "Número de build fora do intervalo suportado na tag $tagName."
            }
            if ($number -gt $highest) { $highest = $number }
        }
    }
    if (-not $baseline) {
        $releaseSummary = @($releaseRows | ForEach-Object { ($_ -split "`t", 5)[0..4] -join ' ' })
        throw "Não encontrei uma release completa WacOS-AAAA-MM-DD.zip para servir de base ao delta. Releases vistas: $($releaseSummary -join '; ')"
    }

    $baseTag = [string]$baseline.tag_name
    $baseSha = [string]$baseline.target_commitish
    if ($baseSha -notmatch '^[0-9a-fA-F]{40}$') {
        $headers = @{
            Accept = 'application/vnd.github+json'
            Authorization = "Bearer $env:GITHUB_TOKEN"
            'X-GitHub-Api-Version' = '2022-11-28'
            'User-Agent' = 'WacOS-GitHub-Actions'
        }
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

    if ($path -in @('build.cmd', 'tools/recursos.ps1')) {
        # CI/build orchestration is not shipped. Product source and runtime asset paths below
        # determine the binaries/files in the delta; don't turn routing-only edits into a full build.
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

# The build-18 updater only recognizes an update ZIP when bin/WacOSShell.exe is present.
# Keep this compatibility anchor in every non-empty delta so older installs can bootstrap to a delta-aware updater.
if ($binaries.Count -gt 0 -or $extraFiles.Count -gt 0) {
    Add-Binaries @('WacOSShell.exe')
}

$binaryList = @($binaries | Sort-Object)
$extraList = @($extraFiles | Sort-Object)
$hasPackageChanges = $binaryList.Count -gt 0 -or $extraList.Count -gt 0
$shouldRelease = $publish -and $hasPackageChanges
$binaryPaths = @($binaryList | ForEach-Object { "bin/$_" })
if ($binaryList.Count -gt 0) { $binaryPaths += 'bin/versao.txt' }

Set-Output 'publish' ([string]$publish).ToLowerInvariant()
Set-Output 'has_package_changes' ([string]$hasPackageChanges).ToLowerInvariant()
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
