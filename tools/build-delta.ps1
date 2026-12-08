# Build only the binaries selected by ci-delta.ps1. Shared source mappings can select several
# targets; reuse one-time resource generation and compile each affected executable/DLL once.
[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$BinariesJson)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root

try { $parsedBinaries = ConvertFrom-Json -InputObject $BinariesJson }
catch { throw "Lista de binários do delta inválida: $($_.Exception.Message)" }
$binaries = @($parsedBinaries | Where-Object { $null -ne $_ -and ([string]$_).Trim() } | ForEach-Object { ([string]$_).Trim() } | Sort-Object -Unique)
if ($binaries.Count -eq 0) { throw 'O build seletivo recebeu uma lista vazia de binários.' }

$targetByBinary = @{
    'WacOSShell.exe' = 'shell-only'
    'WacOSFinder.exe' = 'finder'
    'WacOSSettings.exe' = 'ajustes'
    'WacOSActivityMonitor.exe' = 'monitor'
    'WacOSTerminal.exe' = 'terminal'
    'WacOSCalculator.exe' = 'calculadora'
    'WacOSNotes.exe' = 'notas'
    'WacOSScreenshot.exe' = 'captura'
    'WacOSPreview.exe' = 'preview'
    'WacOSReminders.exe' = 'lembretes'
    'WacOSCalendar.exe' = 'calendario'
    'WacOSTextEdit.exe' = 'textedit'
    'WacOSClock.exe' = 'relogio'
    'WacOSWeather.exe' = 'clima'
    'WacOSContacts.exe' = 'contatos'
    'WacOSPhotos.exe' = 'fotos'
    'WacOSTimeMachine.exe' = 'timemachine'
    'WacOSMusic.exe' = 'musica'
    'WacOSQuickTime.exe' = 'quicktime'
    'WacOSForceQuit.exe' = 'forcar'
    'WacOSTitleBars.exe' = 'titulos'
    'WacOSSetup.exe' = 'setup'
    'WacOSWindow.dll' = 'janelas-only'
    'WacOSWindow32.dll' = 'janelas-only'
    'WacOSGancho.dll' = 'janelas-only'
    'WacOSGancho32.dll' = 'janelas-only'
    'DialogoMac.dll' = 'dialogo-only'
}
$selectedTargets = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($binary in $binaries) {
    if (-not $targetByBinary.ContainsKey($binary)) { throw "Nenhum alvo de build mapeado para o binário '$binary'. Atualize tools/build-delta.ps1." }
    [void]$selectedTargets.Add($targetByBinary[$binary])
}

$targetOrder = @(
    # These targets consume the shared context_menu.obj; run them before independent programs so it is
    # compiled once during first-call preparation and reused for the rest of this selected build.
    'shell-only', 'finder', 'ajustes', 'monitor', 'terminal', 'calculadora', 'notas', 'captura', 'textedit',
    'preview', 'lembretes', 'calendario', 'relogio', 'clima', 'contatos', 'fotos', 'timemachine',
    'musica', 'quicktime', 'forcar', 'titulos', 'janelas-only', 'dialogo-only', 'setup'
)
$targets = @($targetOrder | Where-Object { $selectedTargets.Contains($_) })
if ($targets.Count -eq 0) { throw 'Nenhum alvo compilável foi selecionado para o delta.' }

$resourceByTarget = @{
    'shell-only' = @('WacOSShell')
    'finder' = @('WacOSFinder')
    'ajustes' = @('WacOSSettings')
    'monitor' = @('WacOSActivityMonitor')
    'terminal' = @('WacOSTerminal')
    'calculadora' = @('WacOSCalculator')
    'notas' = @('WacOSNotes')
    'captura' = @('WacOSScreenshot')
    'textedit' = @('WacOSTextEdit')
    'preview' = @('WacOSPreview')
    'lembretes' = @('WacOSReminders')
    'calendario' = @('WacOSCalendar')
    'relogio' = @('WacOSClock')
    'clima' = @('WacOSWeather')
    'contatos' = @('WacOSContacts')
    'fotos' = @('WacOSPhotos')
    'timemachine' = @('WacOSTimeMachine')
    'musica' = @('WacOSMusic')
    'quicktime' = @('WacOSQuickTime')
    'forcar' = @('WacOSForceQuit')
    'titulos' = @('WacOSTitleBars')
    'janelas-only' = @('WacOSWindow', 'WacOSGancho', 'WacOSWindow32', 'WacOSGancho32')
    'dialogo-only' = @()
    'setup' = @('WacOSSetup')
}
foreach ($target in $targets) {
    if (-not $resourceByTarget.ContainsKey($target)) { throw "Nenhum mapa de recursos para o alvo '$target'." }
}
$resourceNames = @($targets | ForEach-Object { $resourceByTarget[$_] } | Where-Object { $_ } | Sort-Object -Unique)
$resourceList = if ($resourceNames.Count) { $resourceNames -join ' ' } else { 'none' }
Write-Host ("Changed binaries: " + ($binaries -join ', '))
Write-Host ("Building only affected targets: " + ($targets -join ', '))
Write-Host ("Generating only selected resources: $resourceList")

$oldSkipPrep = $env:WACOS_SKIP_PREP
$oldResources = $env:WACOS_RESOURCES
try {
    $env:WACOS_RESOURCES = $resourceList
    for ($i = 0; $i -lt $targets.Count; $i++) {
        $env:WACOS_SKIP_PREP = if ($i -eq 0) { '0' } else { '1' }
        $target = $targets[$i]
        Write-Host "Build target: $target"
        & cmd.exe /d /c "call build.cmd $target"
        $buildExitCode = $LASTEXITCODE
        if ($buildExitCode -ne 0) { throw "build.cmd $target failed with exit code $buildExitCode." }
    }
} finally {
    if ($null -eq $oldSkipPrep) { Remove-Item Env:WACOS_SKIP_PREP -ErrorAction SilentlyContinue }
    else { $env:WACOS_SKIP_PREP = $oldSkipPrep }
    if ($null -eq $oldResources) { Remove-Item Env:WACOS_RESOURCES -ErrorAction SilentlyContinue }
    else { $env:WACOS_RESOURCES = $oldResources }
}

$missing = @($binaries | Where-Object { -not (Test-Path -LiteralPath (Join-Path $root "bin\$_") -PathType Leaf) })
if ($missing.Count -gt 0) { throw "Build targets did not produce requested binary files: $($missing -join ', ')" }
