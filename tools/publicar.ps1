# Publishes a new WacOS version on GitHub with the FULL package (programs, icons, SF fonts, macOS sounds and
# cursor), built on this PC: the fonts, sounds and cursor are not in the repository, so GitHub Actions can't build
# this package (it only checks that the code compiles).
#   1. requires a clean local main at the exact commit being published, then pushes it if needed
#   2. waits for that commit's Actions delta, reserves the next build tag as a draft, and builds all package targets
#   3. writes bin\versao.txt, packages with tools\empacotar.ps1, and verifies the complete ZIP
#   4. uploads to the reserved draft and publishes it only after the package checks pass
# Run it from a normal PowerShell of the user (it reads the installed fonts and the cursor in use).
param([string]$Notas = '', [string]$TagFixa = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
$repo = 'dill-lk/WacOS'
$log = Join-Path $root 'dist\publicar.log'
function L($s) { $s | Tee-Object -FilePath $log -Append | Write-Host }
New-Item -ItemType Directory -Force (Join-Path $root 'dist') | Out-Null
"" | Set-Content $log
$branch = [string](git branch --show-current)
if ($LASTEXITCODE -ne 0 -or $branch -ne 'main') { L 'ERRO: publicar.ps1 deve ser executado no branch local main para enviar exatamente o commit preparado'; exit 1 }
$worktree = @(git status --porcelain '--untracked-files=normal')
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui conferir a limpeza do worktree'; exit 1 }
if ($worktree.Count -gt 0) {
    L 'ERRO: commit ou remova as alterações de código antes de publicar; o pacote deve corresponder exatamente ao SHA publicado.'
    foreach ($entry in $worktree) { L $entry }
    exit 1
}

# O push de main também dispara a release delta do GitHub Actions. Espera por ela antes de reservar
# o próximo build-N, para não disputar a mesma tag com esta publicação completa.
$sha = (git rev-parse HEAD).Trim()
if ($sha -notmatch '^[0-9a-fA-F]{40}$') { L 'ERRO: não consegui resolver o commit a publicar'; exit 1 }
$remote = [string](git ls-remote origin refs/heads/main)
if ($LASTEXITCODE -ne 0 -or -not $remote) { L 'ERRO: não consegui consultar origin/main'; exit 1 }
$pushNeeded = ($remote -split '\s+')[0] -ne $sha
if ($pushNeeded) {
    git push -q origin "$($sha):refs/heads/main"
    if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui enviar o commit preparado para origin/main'; exit 1 }
} else {
    L "origin/main já aponta para o commit $sha."
}
# Também espera quando o push já estava feito: uma execução anterior pode ainda estar criando a delta.
$run = $null
for ($i = 0; $i -lt 30 -and -not $run; $i++) {
    $runsJson = gh run list -R $repo --workflow build.yml --branch main --limit 1000 --json 'databaseId,headSha,status,conclusion,event'
    if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui consultar o workflow delta do commit'; exit 1 }
    $matchingRuns = @($runsJson | ConvertFrom-Json | Where-Object { $_.headSha -eq $sha -and $_.event -eq 'push' })
    if ($matchingRuns.Count -gt 0) { $run = $matchingRuns[0] }
    else { Start-Sleep -Seconds 2 }
}
if (-not $run) { L 'ERRO: não encontrei o workflow push deste commit; não vou reservar uma tag que possa colidir'; exit 1 }
if ($run.status -ne 'completed') {
    L "Aguardando a release delta do commit $sha (workflow #$($run.databaseId))..."
    gh run watch $run.databaseId -R $repo --exit-status 2>&1 | ForEach-Object { L "$_" }
    if ($LASTEXITCODE -ne 0) {
        $runJson = gh run view $run.databaseId -R $repo --json 'status,conclusion'
        if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui confirmar que o workflow delta terminou'; exit 1 }
        $run = $runJson | ConvertFrom-Json
        if ($run.status -ne 'completed') { L 'ERRO: o workflow delta continua ativo; não vou alocar uma tag enquanto ele pode publicar'; exit 1 }
        L "AVISO: o workflow delta terminou com '$($run.conclusion)'; vou conferir as tags antes de continuar"
    }
} elseif ($run.conclusion -ne 'success') {
    L "AVISO: o workflow delta terminou com '$($run.conclusion)'; vou conferir as tags antes de continuar"
}
$remoteAfterWait = [string](git ls-remote origin refs/heads/main)
if ($LASTEXITCODE -ne 0 -or -not $remoteAfterWait) { L 'ERRO: não consegui confirmar origin/main depois do workflow'; exit 1 }
if (($remoteAfterWait -split '\s+')[0] -ne $sha) { L 'ERRO: origin/main avançou durante a publicação; atualize o checkout e rode publicar.ps1 novamente'; exit 1 }
# Recalcula depois do workflow (não a contagem: as builds 1 a 16 foram apagadas em 20/11/2026).
$publishedTags = gh api --paginate "repos/$repo/tags?per_page=100" --jq '.[].name'
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui listar as tags para escolher a próxima versão'; exit 1 }
$draftRows = gh api --paginate "repos/$repo/releases?per_page=100" --jq '.[] | select(.draft == true) | [.tag_name, .target_commitish, (.prerelease | tostring)] | @tsv'
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui consultar rascunhos de release'; exit 1 }
$allBuildTags = @($publishedTags) + @($draftRows | ForEach-Object { ($_ -split "`t", 2)[0] })
$buildNumbers = @($allBuildTags | ForEach-Object { if ($_ -match '^build-(\d+)(?:\.\d+)?$') { [int]$Matches[1] } })
$buildNumbers += 17
$n = ($buildNumbers | Measure-Object -Maximum).Maximum + 1
$draftsForCommit = @($draftRows | Where-Object {
    $fields = $_ -split "`t"
    $fields.Count -eq 3 -and $fields[1] -eq $sha -and $fields[2] -eq 'false' -and $fields[0] -match '^build-\d+(?:\.\d+)?$'
})
if ($TagFixa -and $TagFixa -notmatch '^build-\d+(?:\.\d+)?$') { L 'ERRO: -TagFixa deve ter o formato build-N ou build-N.M'; exit 1 }
$resumeDraft = $false
if ($TagFixa) {
    $tag = $TagFixa
    $resumeDraft = @($draftsForCommit | Where-Object { ($_ -split "`t", 2)[0] -eq $tag }).Count -gt 0
} elseif ($draftsForCommit.Count -gt 0) {
    $tag = ($draftsForCommit[0] -split "`t", 2)[0]
    $resumeDraft = $true
} else {
    $tag = "build-$n"
}
$antes = gh api "repos/$repo/releases/latest" --jq '.tag_name' 2>$null
if ($LASTEXITCODE -ne 0) { $antes = '' }
L "versão: $tag ($sha)"
# Reserve a tag before packaging so the Actions allocator sees it; reuse this exact draft after a failed attempt.
if ($resumeDraft) {
    L "Retomando o rascunho $tag reservado para este commit."
} else {
    $rascunho = "O pacote completo da versão $tag está sendo preparado."
    gh release create $tag -R $repo --target $sha --title "WacOS $tag" --notes $rascunho --draft
    if ($LASTEXITCODE -ne 0) { L "ERRO: não consegui reservar a tag $tag como rascunho"; exit 1 }
}
$buildCommands = @('call build.cmd', 'call build.cmd janelas')
$eap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
foreach ($buildCommand in $buildCommands) {
    L "Compilando: $buildCommand"
    & cmd.exe /d /c $buildCommand *>&1 | ForEach-Object { if ($_ -is [Management.Automation.ErrorRecord]) { L $_.ToString() } else { L "$_" } }
    $codigoBuild = $LASTEXITCODE
    if ($codigoBuild -ne 0) {
        $ErrorActionPreference = $eap
        L "ERRO: a compilação '$buildCommand' falhou (código $codigoBuild)"
        exit 1
    }
}
$ErrorActionPreference = $eap
Set-Content -Encoding utf8 (Join-Path $root 'bin\versao.txt') @($tag, $sha, (Get-Date -Format 'yyyy-MM-dd HH:mm'))
$requiredBinaries = @(
    'WacOSShell.exe', 'WacOSFinder.exe', 'WacOSSettings.exe', 'WacOSActivityMonitor.exe', 'WacOSTerminal.exe',
    'WacOSCalculator.exe', 'WacOSNotes.exe', 'WacOSScreenshot.exe', 'WacOSPreview.exe', 'WacOSReminders.exe',
    'WacOSCalendar.exe', 'WacOSTextEdit.exe', 'WacOSClock.exe', 'WacOSWeather.exe', 'WacOSContacts.exe',
    'WacOSPhotos.exe', 'WacOSTimeMachine.exe', 'WacOSMusic.exe', 'WacOSQuickTime.exe', 'WacOSForceQuit.exe',
    'WacOSTitleBars.exe', 'WacOSSetup.exe', 'WacOSWindow.dll', 'WacOSWindow32.dll', 'WacOSGancho.dll', 'WacOSGancho32.dll'
)
$missingBinaries = @($requiredBinaries | Where-Object { -not (Test-Path -LiteralPath (Join-Path $root "bin\$_") -PathType Leaf) })
if ($missingBinaries.Count -gt 0) { L "ERRO: faltam binários compilados: $($missingBinaries -join ', ')"; exit 1 }

$empArgs = @('-SemSistema', '-SemAjustes')
$eap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'empacotar.ps1') @empArgs *>&1 | ForEach-Object { L "$_" }
$codigoEmp = $LASTEXITCODE; $ErrorActionPreference = $eap
if ($codigoEmp -ne 0) { L 'ERRO: o empacotar.ps1 falhou'; exit 1 }  # senão subia o zip mais recente, de outra rodada
$zip = Get-ChildItem (Join-Path $root 'dist') -Filter 'WacOS-*.zip' | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $zip) { L 'ERRO: o pacote não foi gerado'; exit 1 }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [System.IO.Compression.ZipFile]::OpenRead($zip.FullName)
try {
    $entries = @($archive.Entries | ForEach-Object { $_.FullName.Replace('\', '/') })
    $packageHasAuthUX = @($entries | Where-Object { $_ -like 'tools/authux/*' }).Count -gt 0
    $packagedBinBinaries = @($requiredBinaries | Where-Object { $_ -ne 'WacOSSetup.exe' })
    $requiredEntries = @('WacOSSetup.exe', 'instalar.ps1', 'bin/versao.txt') + @($packagedBinBinaries | ForEach-Object { "bin/$_" })
    $missingEntries = @($requiredEntries | Where-Object { $entries -notcontains $_ })
    if ($missingEntries.Count -gt 0) { L "ERRO: o pacote completo não contém: $($missingEntries -join ', ')"; throw 'ZIP completo inválido.' }
    $versionEntry = $archive.GetEntry('bin/versao.txt')
    $reader = [IO.StreamReader]::new($versionEntry.Open())
    try { $versionLines = @($reader.ReadToEnd() -split '\r?\n') } finally { $reader.Dispose() }
    if ($versionLines.Count -lt 2 -or $versionLines[0].Trim() -ne $tag -or $versionLines[1].Trim() -ine $sha) {
        L 'ERRO: a versão/SHA dentro do pacote não corresponde ao rascunho'; throw 'Metadados de versão do ZIP inválidos.'
    }
} finally { $archive.Dispose() }

if (-not $Notas) {
    $commitMessages = @()
    if ($antes) {
        $commitMessages = @(git log '--pretty=format:- %s' "$antes..$sha")
        if ($LASTEXITCODE -ne 0) { L 'AVISO: não consegui montar as notas a partir da release anterior'; $commitMessages = @() }
    }
    if ($commitMessages.Count -gt 0) { $Notas = $commitMessages -join "`n" }
    elseif ($antes) { $Notas = "Full package for $tag at commit $sha. See the previous release $antes for change notes." }
    else { $Notas = '- New version' }
}
$nf = Join-Path $root 'dist\notas.md'
Set-Content -Encoding utf8 $nf $Notas
$assets = @($zip.FullName)
# AuthUX (experimental, GPL-3.0): o código-fonte dele vai junto da release que leva a DLL (exigência da licença)
# (em .tar.gz, não .zip: o atualizador do WacOS baixa o primeiro .zip da release e pegaria o código no lugar do pacote)
$fonteAuthUX = Get-ChildItem @((Join-Path $env:USERPROFILE 'Documents\AuthUX'), (Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'AuthUX')) -Filter 'AuthUX-source*.tar.gz' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($fonteAuthUX) { $assets += $fonteAuthUX.FullName; L "AuthUX: código-fonte anexado ($($fonteAuthUX.Name))" }
elseif ($packageHasAuthUX) { L 'ERRO: o pacote leva o AuthUX mas falta o zip do código-fonte (GPL-3.0)'; throw 'Falta o código-fonte do AuthUX.' }
$releaseViewJson = gh release view $tag -R $repo --json 'tagName,isDraft,isPrerelease,targetCommitish,assets'
if ($LASTEXITCODE -ne 0) { L "ERRO: não consegui verificar o rascunho $tag antes do upload"; exit 1 }
$releaseView = $releaseViewJson | ConvertFrom-Json
if (-not $releaseView.isDraft -or $releaseView.isPrerelease -or $releaseView.tagName -ne $tag -or $releaseView.targetCommitish -ne $sha) {
    L "ERRO: o rascunho $tag não corresponde ao commit $sha; nada será publicado"; exit 1
}
# A tentativa anterior pode ter feito upload parcial; limpe os assets do rascunho antes de reenviar.
foreach ($asset in $releaseView.assets) {
    gh release delete-asset $tag $asset.name -R $repo --yes
    if ($LASTEXITCODE -ne 0) { L "ERRO: não consegui remover o asset antigo $($asset.name) do rascunho"; exit 1 }
}
gh release upload $tag @assets -R $repo
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui anexar os arquivos à release completa'; exit 1 }
$remoteBeforePublish = [string](git ls-remote origin refs/heads/main)
if ($LASTEXITCODE -ne 0 -or -not $remoteBeforePublish) { L 'ERRO: não consegui confirmar origin/main antes de publicar'; exit 1 }
if (($remoteBeforePublish -split '\s+')[0] -ne $sha) { L 'ERRO: origin/main avançou durante o empacotamento; deixei o rascunho intacto e não publiquei uma versão desatualizada'; exit 1 }
$currentTags = gh api --paginate "repos/$repo/tags?per_page=100" --jq '.[].name'
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui conferir as tags antes de publicar'; exit 1 }
$currentReleaseTags = gh api --paginate "repos/$repo/releases?per_page=100" --jq '.[].tag_name'
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui conferir as releases antes de publicar'; exit 1 }
$allCurrentTags = @($currentTags) + @($currentReleaseTags)
$buildVersions = @($allCurrentTags | ForEach-Object {
    if ($_ -match '^build-(\d+)(?:\.(\d+))?$') {
        $minor = if ($Matches[2]) { [int]$Matches[2] } else { 0 }
        [version]::new([int]$Matches[1], $minor)
    }
})
$latestBuild = $buildVersions | Sort-Object | Select-Object -Last 1
if (-not $latestBuild) { $latestBuild = [version]::new(0, 0) }
if ($tag -match '^build-(\d+)(?:\.(\d+))?$') {
    $tagMinor = if ($Matches[2]) { [int]$Matches[2] } else { 0 }
    $tagVersion = [version]::new([int]$Matches[1], $tagMinor)
} else { $tagVersion = [version]::new($n, 0) }
$latestFlag = if ($latestBuild -gt $tagVersion) { '--latest=false' } else { '--latest' }
gh release edit $tag -R $repo --title "WacOS $tag" --notes-file $nf '--draft=false' $latestFlag
if ($LASTEXITCODE -ne 0) { L 'ERRO: não consegui publicar a release completa'; exit 1 }
L "publicado: $tag ($([math]::Round($zip.Length / 1048576)) MB)"
