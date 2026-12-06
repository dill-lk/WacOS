# Updates WacOS from GitHub (System Settings > General > Software Update).
# Every commit on GitHub builds a new package (GitHub Actions, .github\workflows\build.yml) published as the
# "latest" release, with bin\versao.txt inside (line 1: the version, e.g. build-12; line 2: the commit; line 3: the date).
#  -Verificar -Saida <file>: only checks (System Settings calls it when the page opens) and writes one item per line:
#     atual=<installed version>  novo=<latest version>  data=<its date>  erro=<reason>  commit=<message> (what is missing)
#  without -Verificar: downloads the .zip, extracts it to a temp folder and runs its instalar.ps1 -Atualizar -Silencioso
#     (replaces only programs, icons, sounds and tools; settings stay)
# Private repository: the GitHub token goes in %APPDATA%\Shell\github-token.txt (read-only is enough).
param([switch]$Verificar, [string]$Saida = '', [string]$Bin = '')
$ErrorActionPreference = 'Stop'
$repo = 'dill-lk/WacOS'
if (-not $Bin) { $Bin = Join-Path $env:LOCALAPPDATA 'Programs\WacOS\bin' }
$out = New-Object System.Collections.Generic.List[string]

function Grava { if ($Saida) { Set-Content -Encoding utf8 $Saida $out } }
function Fim($msg, $espera = 4) { if ($Verificar) { Grava; exit }; Write-Host $msg; Start-Sleep $espera; exit }
function Erro($msg) { $out.Add("erro=$msg"); Fim $msg 8 }

if (-not $Verificar) { try { $host.UI.RawUI.WindowTitle = 'WacOS - Update' } catch { } }  # sem console na instalação automática em segundo plano
$atual = ''; $atualSha = ''
$vf = Join-Path $Bin 'versao.txt'
if (Test-Path $vf) { $v = @(Get-Content $vf); if ($v.Count -ge 1) { $atual = $v[0].Trim() }; if ($v.Count -ge 2) { $atualSha = $v[1].Trim() } }
$out.Add("atual=$atual")
if (-not $Verificar) { Write-Host "Installed WacOS: $(if ($atual) { $atual } else { 'unknown version' })" }

$h = @{ 'User-Agent' = 'WacOS-atualizador'; 'Accept' = 'application/vnd.github+json' }
$tf = Join-Path $env:APPDATA 'Shell\github-token.txt'
if (Test-Path $tf) { $h['Authorization'] = 'Bearer ' + (Get-Content $tf -TotalCount 1).Trim() }
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

if (-not $Verificar) { Write-Host 'Looking for the latest version on GitHub...' }
$rel = $null
try { $rel = Invoke-RestMethod -Headers $h -Uri "https://api.github.com/repos/$repo/releases/latest" }
catch {
    $code = 0; try { $code = $_.Exception.Response.StatusCode.value__ } catch {}
    $apiErr = $_.Exception.Message
    # without the API (60 requests per hour per IP without a login; ISPs that share one IP among many customers hit
    # that): the public release page has the same data. /releases/latest leads to the tag, and
    # /releases/expanded_assets/<tag> lists the .zip with its SHA-256.
    try {
        $wh = @{ 'User-Agent' = 'WacOS-atualizador' }
        $pg = Invoke-WebRequest -UseBasicParsing -Headers $wh -Uri "https://github.com/$repo/releases/latest"
        if ($pg.Content -match "/$repo/releases/expanded_assets/([^""'?#]+)") {
            $tag = $Matches[1]
            $as = (Invoke-WebRequest -UseBasicParsing -Headers $wh -Uri "https://github.com/$repo/releases/expanded_assets/$tag").Content
            if ($as -match "href=""(/$repo/releases/download/$([regex]::Escape($tag))/([^""]+\.zip))""") {
                $href = $Matches[1]; $name = $Matches[2]; $dig = ''
                $rest = $as.Substring($as.IndexOf($href))
                if ($rest -match 'sha256:([0-9a-f]{64})') { $dig = "sha256:$($Matches[1])" }
                $rel = [pscustomobject]@{ tag_name = $tag; published_at = ''; body = '';
                    assets = @([pscustomobject]@{ name = $name; size = 0; digest = $dig; url = "https://github.com$href" }) }
            }
        }
    } catch {}
    if (-not $rel) {
        if ($code -eq 404) { Erro "no release found at github.com/$repo (private repository? put a token in $tf)" }
        Erro "could not reach GitHub ($apiErr)"
    }
}
$novo = $rel.tag_name
$out.Add("novo=$novo")
if ($rel.published_at) { $out.Add("data=$(([datetime]$rel.published_at).ToLocalTime().ToString('dd/MM/yyyy HH:mm'))") }
$releaseSha = [string]$rel.target_commitish
if ($atual -and $atual -eq $novo -and ($releaseSha -notmatch '^[0-9a-fA-F]{40}$' -or $atualSha -ieq $releaseSha)) { Fim 'WacOS is up to date.' }

# what is missing: the commits between the installed version and the new one (else the release notes)
$msgs = @()
if ($atualSha) {
    try {
        $cmp = Invoke-RestMethod -Headers $h -Uri "https://api.github.com/repos/$repo/compare/$atualSha...$novo"
        $msgs = @($cmp.commits | ForEach-Object { ($_.commit.message -split "`n")[0] })
        [array]::Reverse($msgs)  # newest first
    } catch {}
}
if (-not $msgs -and $rel.body) { $msgs = @($rel.body -split "`n" | ForEach-Object { $_.Trim().TrimStart('-', '*', ' ') } | Where-Object { $_ }) }
foreach ($m in ($msgs | Select-Object -First 40)) { $out.Add("commit=$m") }
if ($Verificar) { Fim '' }

Write-Host "Latest version: $novo"
if ($msgs) { Write-Host 'What changes:'; $msgs | Select-Object -First 20 | ForEach-Object { Write-Host "  - $_" } }
$asset = $rel.assets | Where-Object { $_.name -like '*.zip' } | Select-Object -First 1
if (-not $asset) { Fim 'The latest release has no .zip package.' 8 }
if ($asset.digest -match '^sha256:([0-9a-fA-F]{64})$') { $expectedSha = $Matches[1].ToUpperInvariant() }
else { Fim 'The latest release has no valid SHA-256; refusing an unverifiable update.' 8 }
$expectedSize = 0L
try { if ($asset.size) { $expectedSize = [long]$asset.size } }
catch { Fim 'The release reports an invalid package size.' 8 }
if ($expectedSize -lt 0) { Fim 'The release reports an invalid package size.' 8 }
$tmp = Join-Path $env:TEMP ('wacos-atualizar-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force $tmp | Out-Null
$zip = Join-Path $tmp $asset.name
Write-Host "Downloading $($asset.name)$(if ($expectedSize) { " ($([math]::Round($expectedSize / 1048576)) MB)" })..."
$dh = $h.Clone(); $dh['Accept'] = 'application/octet-stream'
$ProgressPreference = 'SilentlyContinue'  # the PowerShell progress bar makes downloads very slow
try {
    Invoke-WebRequest -UseBasicParsing -Headers $dh -Uri $asset.url -OutFile $zip
    $download = Get-Item -LiteralPath $zip
    if ($download.Length -le 0) { throw 'The downloaded file is empty.' }
    if ($expectedSize -gt 0 -and $download.Length -ne $expectedSize) { throw "Expected $expectedSize bytes but received $($download.Length)." }
    if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $expectedSha) { throw 'SHA-256 does not match the release asset.' }
} catch {
    $downloadError = $_.Exception.Message
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Fim "The download did not pass integrity checks: $downloadError Nothing was installed." 8
}
Write-Host 'SHA-256 and package size checked.'
Write-Host 'Extracting...'
$packageDir = Join-Path $tmp 'pacote'
try {
    Expand-Archive -LiteralPath $zip -DestinationPath $packageDir -Force
    $script = Get-ChildItem -LiteralPath $packageDir -Recurse -File -Filter instalar.ps1 | Select-Object -First 1
    if (-not $script) { throw 'The package has no instalar.ps1.' }
    $packageRoot = $script.Directory.FullName
    $versionFile = Join-Path $packageRoot 'bin\versao.txt'
    if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) { throw 'The package has no bin\versao.txt.' }
    $packageVersion = @(Get-Content -LiteralPath $versionFile -Encoding utf8)
    if ($packageVersion.Count -lt 2) { throw 'The package version metadata is incomplete.' }
    $packageTag = $packageVersion[0].Trim()
    $packageSha = $packageVersion[1].Trim()
    if ($packageTag -ne $novo -or $packageSha -notmatch '^[0-9a-fA-F]{40}$') { throw 'The package tag or commit SHA is invalid or does not match the release.' }
    $releaseSha = [string]$rel.target_commitish
    if ($releaseSha -match '^[0-9a-fA-F]{40}$' -and $packageSha -ine $releaseSha) { throw 'The package commit SHA does not match the release target.' }
    $deltaPath = Join-Path $packageRoot 'delta.json'
    if (Test-Path -LiteralPath $deltaPath -PathType Leaf) {
        $delta = Get-Content -LiteralPath $deltaPath -Raw -Encoding utf8 | ConvertFrom-Json
        $formatType = if ($null -ne $delta.format) { $delta.format.GetType().FullName } else { '' }
        $integerTypes = @('System.Byte', 'System.SByte', 'System.Int16', 'System.UInt16', 'System.Int32', 'System.UInt32', 'System.Int64', 'System.UInt64')
        if ($formatType -notin $integerTypes -or $delta.format -ne 1 -or $delta.kind -ne 'delta' -or $delta.strategy -ne 'cumulative-from-base') {
            throw 'The delta manifest format or strategy is invalid.'
        }
        $baseTag = [string]$delta.base.tag; $targetTag = [string]$delta.target.tag
        $baseSha = [string]$delta.base.sha; $targetSha = [string]$delta.target.sha
        if ($baseTag -match '^build-(\d+)$') { $baseBuild = [int]$Matches[1] }
        else { throw 'The delta base tag is invalid.' }
        if ($targetTag -match '^build-(\d+)$') { $targetBuild = [int]$Matches[1] }
        else { throw 'The delta target tag is invalid.' }
        if ($targetBuild -le $baseBuild -or $targetTag -ne $novo -or
            $baseSha -notmatch '^[0-9a-fA-F]{40}$' -or $targetSha -notmatch '^[0-9a-fA-F]{40}$' -or
            $targetSha -ine $packageSha) { throw 'The delta base/target metadata does not match the package.' }
if ($atual -notmatch '^build-(\d+)$') { throw 'The installed version tag is missing or invalid.' }
        $installedBuild = [int]$Matches[1]
        if ($atualSha -notmatch '^[0-9a-fA-F]{40}$') { throw 'The installed commit SHA is missing or invalid.' }
        if ($installedBuild -lt $baseBuild -or $installedBuild -gt $targetBuild) { throw 'This delta is not compatible with the installed build.' }
        if (($installedBuild -eq $baseBuild -and $atualSha -ine $baseSha) -or
            ($installedBuild -eq $targetBuild -and $atualSha -ine $targetSha)) { throw 'The installed commit does not match the delta base or target.' }
    } else {
        $installedVersion = $null; $packageVersionNumber = $null
        if ($atual -match '^build-(\d+)(?:\.(\d+))?$') {
            $minor = if ($Matches[2]) { [int]$Matches[2] } else { 0 }
            $installedVersion = [version]::new([int]$Matches[1], $minor)
        }
        if ($packageTag -match '^build-(\d+)(?:\.(\d+))?$') {
            $minor = if ($Matches[2]) { [int]$Matches[2] } else { 0 }
            $packageVersionNumber = [version]::new([int]$Matches[1], $minor)
        }
        if ($installedVersion -and $packageVersionNumber -and $packageVersionNumber -lt $installedVersion) { throw 'The full package is older than the installed version.' }
    }
} catch {
    $packageError = $_.Exception.Message
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Fim "The downloaded package is invalid: $packageError Nothing was installed." 8
}
Write-Host 'Package and delta metadata checked.'
Write-Host 'Installing (only the files that changed; WacOS closes and reopens by itself)...'
# in this same PowerShell, no second PowerShell started on the downloaded file
& $script.FullName -Atualizar -Silencioso
try {
    $installedAfter = @(Get-Content -LiteralPath $vf -Encoding utf8)
    if ($installedAfter.Count -lt 2 -or $installedAfter[0].Trim() -ne $packageTag -or $installedAfter[1].Trim() -ine $packageSha) {
        throw 'The installed version does not match the verified package target.'
    }
} catch {
    $installError = $_.Exception.Message
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Fim "The installer did not complete the verified update: $installError" 8
}
Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
Fim "Done: WacOS $novo installed."
