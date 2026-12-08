# Cria uma atualização cumulativa mínima: só os executáveis/DLLs e arquivos de dados alterados
# desde a última release completa, mais o instalador pequeno que sabe aplicar um delta.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][AllowEmptyCollection()][string[]]$Binaries,
    [string[]]$ExtraFiles = @(),
    [Parameter(Mandatory = $true)][string]$Zip,
    [Parameter(Mandatory = $true)][string]$Tag,
    [Parameter(Mandatory = $true)][string]$Sha,
    [Parameter(Mandatory = $true)][string]$Date,
    [Parameter(Mandatory = $true)][string]$BaseTag,
    [Parameter(Mandatory = $true)][string]$BaseSha
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$stage = Join-Path $root ('dist\WacOS-Delta-Staging-' + [Guid]::NewGuid().ToString('N'))
$binSource = Join-Path $root 'bin'
$manifestBinaries = New-Object System.Collections.Generic.List[string]
$manifestFiles = New-Object System.Collections.Generic.List[string]

function Copy-PackageFile([string]$SourceRelative, [string]$DestinationRelative) {
    $source = Join-Path $root ($SourceRelative.Replace('/', '\'))
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "Arquivo delta ausente: $SourceRelative" }
    if ($DestinationRelative -match '(^|/)\.\.(/|$)' -or [IO.Path]::IsPathRooted($DestinationRelative)) {
        throw "Caminho de destino inválido no delta: $DestinationRelative"
    }
    $destination = Join-Path $stage ($DestinationRelative.Replace('/', '\'))
    New-Item -ItemType Directory -Force (Split-Path $destination -Parent) | Out-Null
    Copy-Item -LiteralPath $source -Destination $destination -Force
    $manifestFiles.Add($DestinationRelative.Replace('\', '/'))
}

try {
    if ($Binaries.Count -eq 0 -and $ExtraFiles.Count -eq 0) { throw 'O delta não contém nenhum arquivo atualizado.' }
    if ($Binaries -notcontains 'WacOSShell.exe') {
        throw 'Todo delta precisa incluir bin/WacOSShell.exe: o atualizador da build-18 usa esse arquivo para reconhecer o pacote.'
    }
    if ($Tag -notmatch '^build-\d+$' -or $BaseTag -notmatch '^build-\d+$') { throw 'A etiqueta do delta ou da base não é build-N.' }
    if ($Sha -notmatch '^[0-9a-fA-F]{40}$' -or $BaseSha -notmatch '^[0-9a-fA-F]{40}$') { throw 'O SHA do delta ou da base não é válido.' }

    New-Item -ItemType Directory -Force (Join-Path $stage 'bin') | Out-Null
    foreach ($name in @($Binaries | Sort-Object -Unique)) {
        if ($name -notmatch '^(WacOS[A-Za-z0-9]*|DialogoMac)\.(exe|dll)$') { throw "Nome de binário inválido: $name" }
        $source = Join-Path $binSource $name
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "O build não gerou bin\$name, pedido pelo mapeamento de delta." }
        if ($name -ieq 'WacOSSetup.exe') {
            Copy-Item -LiteralPath $source -Destination (Join-Path $stage $name) -Force
            $manifestBinaries.Add($name)
        } else {
            Copy-Item -LiteralPath $source -Destination (Join-Path $stage "bin\$name") -Force
            $manifestBinaries.Add("bin/$name")
        }
    }

    foreach ($path in @($ExtraFiles | Sort-Object -Unique)) {
        $relative = $path.Replace('\', '/').TrimStart('/')
        if ($relative -match '(^|/)\.\.(/|$)' -or $relative -notmatch '^(tools|icones|sons|cursor|instalador)/[^/]+(?:/[^/]+)*$') {
            throw "Arquivo extra fora das pastas permitidas: $path"
        }
        if ($relative -like 'instalador/*') {
            $destination = $relative.Substring('instalador/'.Length)
            if ($destination -ieq 'instalar.ps1') { continue } # sempre copiamos a versão atual abaixo
        } elseif ($relative -like 'cursor/Leopard/*') {
            $destination = 'cursor-leopard/Leopard/' + $relative.Substring('cursor/Leopard/'.Length)
        } else {
            $destination = $relative
        }
        Copy-PackageFile $relative $destination
    }

    Copy-PackageFile 'instalador/instalar.ps1' 'instalar.ps1'
    $versionFile = Join-Path $stage 'bin\versao.txt'
    Set-Content -LiteralPath $versionFile -Encoding utf8 -Value @($Tag, $Sha.ToLowerInvariant(), $Date)
    $manifestFiles.Add('bin/versao.txt')

    $manifest = [ordered]@{
        format = 1
        kind = 'delta'
        strategy = 'cumulative-from-base'
        base = [ordered]@{ tag = $BaseTag; sha = $BaseSha.ToLowerInvariant() }
        target = [ordered]@{ tag = $Tag; sha = $Sha.ToLowerInvariant(); date = $Date }
        binaries = @($manifestBinaries.ToArray())
        files = @($manifestFiles.ToArray())
    }
    $manifest | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $stage 'delta.json') -Encoding utf8

    $zipPath = [IO.Path]::GetFullPath($Zip)
    New-Item -ItemType Directory -Force (Split-Path $zipPath -Parent) | Out-Null
    if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
    Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zipPath -CompressionLevel Optimal

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
    try {
        $entries = @($archive.Entries | ForEach-Object { $_.FullName.Replace('\', '/') })
        $required = @('instalar.ps1', 'delta.json', 'bin/versao.txt') + @($manifestBinaries.ToArray()) + @($manifestFiles.ToArray())
        $missing = @($required | Sort-Object -Unique | Where-Object { $entries -notcontains $_ })
        if ($missing.Count -gt 0) { throw "O ZIP delta ficou incompleto: $($missing -join ', ')" }
    } finally {
        $archive.Dispose()
    }
    $zipSizeMB = [math]::Round((Get-Item -LiteralPath $zipPath).Length / 1048576, 1)
    Write-Host "Delta criado: $zipPath ($($zipSizeMB) MB); $($manifestBinaries.Count) binários, base $($BaseTag)."
} finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
