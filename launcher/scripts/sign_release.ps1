param(
    [string]$PfxPath = "",
    [string]$PfxPassword = "",
    [string]$CertThumbprint = "",
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [string]$ReleaseDir = "$PSScriptRoot\..\..\release_upload\ShatteredMemories_PC"
)

$ErrorActionPreference = "Stop"

# Localizar signtool.exe del Windows 10/11 SDK
$signtool = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -match "\\x64\\signtool\.exe$" } |
    Sort-Object FullName -Descending |
    Select-Object -First 1 -ExpandProperty FullName

if (-not $signtool) {
    Write-Error "No se encontro signtool.exe en Windows Kits\10\bin."
    exit 1
}

$targets = @(
    (Join-Path $ReleaseDir "ShatteredMemoriesLauncher.exe"),
    (Join-Path $ReleaseDir "ps2EntryRunner.exe")
)

foreach ($exe in $targets) {
    if (-not (Test-Path $exe)) {
        Write-Error "Ejecutable no encontrado: $exe"
        exit 1
    }
}

if (-not $PfxPath -and -not $CertThumbprint) {
    Write-Host "Uso para firmar con certificado Authenticode valido (elimina SmartScreen y Smart App Control en todas las PCs):" -ForegroundColor Cyan
    Write-Host "  .\sign_release.ps1 -PfxPath 'C:\ruta\certificado.pfx' -PfxPassword 'clave'"
    Write-Host "  .\sign_release.ps1 -CertThumbprint 'SHA1_THUMBPRINT_DEL_CERTIFICADO'"
    exit 0
}

foreach ($exe in $targets) {
    Write-Host "Firmando $exe con Authenticode SHA-256..." -ForegroundColor Green
    if ($PfxPath) {
        $args = @("sign", "/fd", "SHA256", "/td", "SHA256", "/tr", $TimestampUrl, "/f", $PfxPath)
        if ($PfxPassword) { $args += @("/p", $PfxPassword) }
        $args += $exe
        & $signtool @args
    } else {
        & $signtool sign /fd SHA256 /td SHA256 /tr $TimestampUrl /sha1 $CertThumbprint $exe
    }
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Fallo la firma de $exe"
        exit $LASTEXITCODE
    }
    & $signtool verify /pa /v $exe
}
Write-Host "Firma Authenticode completada y verificada correctamente." -ForegroundColor Green
