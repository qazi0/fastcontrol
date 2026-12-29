param(
    [string]$FilePath = "C:\fc-work\build-rel\fastcontrol.exe",
    [string]$PfxPath = "",
    [string]$Thumbprint = "",
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [switch]$VerifyOnly
)

$ProgressPreference = "SilentlyContinue"
$ErrorActionPreference = "Stop"

function Resolve-SignTool {
    $cmd = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source) {
        return $cmd.Source
    }
    $kitsRoot = "C:\Program Files (x86)\Windows Kits\10\bin"
    if (Test-Path $kitsRoot) {
        $candidates = Get-ChildItem -Path $kitsRoot -Filter "signtool.exe" -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\signtool\.exe$' } |
            Sort-Object FullName -Descending
        if ($candidates) {
            return $candidates[0].FullName
        }
    }
    throw "signtool.exe not found. Install the Windows 10/11 SDK or run inside a VS Developer Prompt."
}

if (-not (Test-Path $FilePath)) {
    throw "Target binary not found: $FilePath"
}

$resolvedPath = (Resolve-Path $FilePath).Path
$signTool = Resolve-SignTool

if ($VerifyOnly) {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    & $signTool verify /pa /v $resolvedPath
    $rc = $LASTEXITCODE
    $ErrorActionPreference = $prev
    exit $rc
}

if ([string]::IsNullOrWhiteSpace($PfxPath) -and [string]::IsNullOrWhiteSpace($Thumbprint)) {
    throw "Specify either -PfxPath (with `$env:FC_WIN_SIGN_PFX_PASSWORD) or -Thumbprint, or pass -VerifyOnly."
}
if (-not [string]::IsNullOrWhiteSpace($PfxPath) -and -not [string]::IsNullOrWhiteSpace($Thumbprint)) {
    throw "Specify only one of -PfxPath or -Thumbprint."
}

$signArgs = @(
    "sign",
    "/fd", "SHA256",
    "/td", "SHA256",
    "/tr", $TimestampUrl,
    "/d", "FastControl",
    "/du", "https://github.com/qazi0/fastcontrol"
)

if (-not [string]::IsNullOrWhiteSpace($PfxPath)) {
    if (-not (Test-Path $PfxPath)) {
        throw "PFX certificate file not found: $PfxPath"
    }
    $signArgs += @("/f", (Resolve-Path $PfxPath).Path)
    $pfxPass = $env:FC_WIN_SIGN_PFX_PASSWORD
    if (-not [string]::IsNullOrEmpty($pfxPass)) {
        $signArgs += @("/p", $pfxPass)
    }
} else {
    $cleanThumb = ($Thumbprint -replace '[^0-9a-fA-F]', '').ToUpperInvariant()
    if ($cleanThumb.Length -ne 40) {
        throw "Thumbprint must be a 40-character SHA-1 hex string."
    }
    $signArgs += @("/sha1", $cleanThumb)
}

$signArgs += $resolvedPath

Write-Host "Signing $resolvedPath with SHA-256 and RFC 3161 timestamp ($TimestampUrl)..."
$prev = $ErrorActionPreference
$ErrorActionPreference = "Continue"
& $signTool @signArgs
$rc = $LASTEXITCODE
$ErrorActionPreference = $prev
if ($rc -ne 0) {
    throw "signtool sign failed with exit code $rc"
}

Write-Host "Verifying Authenticode signature on $resolvedPath..."
$prev = $ErrorActionPreference
$ErrorActionPreference = "Continue"
& $signTool verify /pa /v $resolvedPath
$vrc = $LASTEXITCODE
$ErrorActionPreference = $prev
if ($vrc -ne 0) {
    throw "signtool verify failed with exit code $vrc"
}
Write-Host "SIGNATURE_VERIFIED_OK"
