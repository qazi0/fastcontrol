param(
    [string]$Destination = 'dist',
    [ValidateSet('arm64','amd64')][string]$Architecture,
    [string]$DepsDir = 'C:\fc-deps',
    [string]$PfxPath = '',
    [string]$Thumbprint = '',
    [switch]$LegacyGo
)
$ErrorActionPreference = 'Stop'
$NativeArchitecture = switch ([Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString()) {
    'Arm64' { 'arm64' }
    'X64' { 'amd64' }
    default { throw 'Build on 64-bit Windows (x64 or ARM64)' }
}
if (-not $Architecture) { $Architecture = $NativeArchitecture }
if ($Architecture -ne $NativeArchitecture) { throw 'Build and verify each Windows package on a matching native runner' }
$ExpectedMachine = if ($Architecture -eq 'arm64') { 0xaa64 } else { 0x8664 }
$CMakeArchitecture = if ($Architecture -eq 'arm64') { 'ARM64' } else { 'x64' }
$AssetName = "fastcontrol_windows_$Architecture.zip"
$ChecksumName = "SHA256SUMS_windows_$Architecture"
function Get-PEDependencies([string]$Path) {
    $Bytes = [IO.File]::ReadAllBytes($Path)
    $PE = [BitConverter]::ToInt32($Bytes, 60)
    if ([BitConverter]::ToUInt16($Bytes, $PE + 4) -ne $ExpectedMachine) { throw "Package executable architecture does not match $Architecture" }
    $Count = [BitConverter]::ToUInt16($Bytes, $PE + 6)
    $OptionalSize = [BitConverter]::ToUInt16($Bytes, $PE + 20)
    $Optional = $PE + 24
    $Sections = for ($Index = 0; $Index -lt $Count; $Index++) {
        $At = $Optional + $OptionalSize + 40 * $Index
        [PSCustomObject]@{Size=[Math]::Max([BitConverter]::ToUInt32($Bytes,$At+8),[BitConverter]::ToUInt32($Bytes,$At+16));RVA=[BitConverter]::ToUInt32($Bytes,$At+12);Raw=[BitConverter]::ToUInt32($Bytes,$At+20)}
    }
    $Offset = { param([uint32]$RVA)
        foreach ($Section in $Sections) { if ($RVA -ge $Section.RVA -and $RVA -lt $Section.RVA + $Section.Size) { return [int]($Section.Raw + $RVA - $Section.RVA) } }
        throw 'Invalid PE Address'
    }
    $At = & $Offset ([BitConverter]::ToUInt32($Bytes,$Optional+120))
    while ([BitConverter]::ToUInt32($Bytes,$At+12) -ne 0) {
        $Name = & $Offset ([BitConverter]::ToUInt32($Bytes,$At+12))
        $End = $Name
        while ($Bytes[$End] -ne 0) { $End++ }
        [Text.Encoding]::ASCII.GetString($Bytes,$Name,$End-$Name)
        $At += 20
    }
}
$Root = Split-Path $PSScriptRoot -Parent
Set-Location $Root
if (-not $LegacyGo -and -not $env:VSCMD_VER) {
    $VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $VsPath = if (Test-Path $VsWhere) { (& $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1) } else { '' }
    if (-not $VsPath -and (Test-Path $VsWhere)) {
        $VsPath = (& $VsWhere -latest -products * -property installationPath | Select-Object -First 1)
    }
    $VcVarsAll = if ($VsPath) { Join-Path $VsPath 'VC\Auxiliary\Build\vcvarsall.bat' } else { '' }
    $VcVars64 = if ($VsPath) { Join-Path $VsPath 'VC\Auxiliary\Build\vcvars64.bat' } else { '' }
    $VcArch = if ($Architecture -eq 'arm64') { 'arm64' } else { 'x64' }
    if ($VcVarsAll -and (Test-Path $VcVarsAll)) {
        $EnvLines = cmd.exe /c "`"$VcVarsAll`" $VcArch >nul && set"
        foreach ($Line in $EnvLines) {
            if ($Line -match '^([^=]+)=(.*)$') {
                [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
            }
        }
    } elseif ($VcVars64 -and (Test-Path $VcVars64)) {
        $EnvLines = cmd.exe /c "`"$VcVars64`" >nul && set"
        foreach ($Line in $EnvLines) {
            if ($Line -match '^([^=]+)=(.*)$') {
                [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
            }
        }
    }
}
$Destination = [IO.Path]::GetFullPath($Destination)
New-Item -ItemType Directory -Force $Destination | Out-Null
$Work = Join-Path ([IO.Path]::GetTempPath()) ([Guid]::NewGuid().ToString())
New-Item -ItemType Directory $Work | Out-Null
try {
    $SourceArchive = Join-Path $Work 'whisper.tar.gz'
    Invoke-WebRequest 'https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v1.9.5.tar.gz' -OutFile $SourceArchive
    if ((Get-FileHash $SourceArchive -Algorithm SHA256).Hash.ToLowerInvariant() -ne 'ff1a9053feb509ff9d7729703355541ae9690073a6b1c40eb692c962e0dc1720') { throw 'Whisper Source Checksum Failed' }
    tar -xzf $SourceArchive -C $Work
    if ($LASTEXITCODE -ne 0) { throw 'Whisper Extraction Failed' }
    $Build = Join-Path $Work 'build'
    [string[]]$CPUOptions = if ($Architecture -eq 'arm64') { @('-DGGML_CPU_ARM_ARCH=armv8-a') } else { @('-DGGML_AVX=OFF','-DGGML_AVX2=OFF','-DGGML_FMA=OFF','-DGGML_F16C=OFF') }
    $UseNinjaClang = (Get-Command ninja -ErrorAction SilentlyContinue) -and (Get-Command clang-cl -ErrorAction SilentlyContinue)
    $WhisperGenArgs = if ($UseNinjaClang) {
        @('-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_C_COMPILER=clang-cl', '-DCMAKE_CXX_COMPILER=clang-cl')
    } else {
        @('-A', $CMakeArchitecture, '-T', 'ClangCL')
    }
    cmake -S (Join-Path $Work 'whisper.cpp-1.9.5') -B $Build @WhisperGenArgs '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW' '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded' -DBUILD_SHARED_LIBS=OFF -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_SERVER=OFF -DWHISPER_CURL=OFF -DWHISPER_BUILD_IS_DEV=OFF -DGGML_NATIVE=OFF -DGGML_OPENMP=OFF @CPUOptions
    if ($LASTEXITCODE -ne 0) { throw 'Speech Configure Failed' }
    cmake --build $Build --config Release --target whisper-cli --parallel 4
    if ($LASTEXITCODE -ne 0) { throw 'Speech Build Failed' }
    $WhisperBin = Join-Path $Build 'bin/Release/whisper-cli.exe'
    if (-not (Test-Path $WhisperBin)) { $WhisperBin = Join-Path $Build 'bin/whisper-cli.exe' }
    if (-not (Test-Path $WhisperBin)) { throw 'Built whisper-cli.exe Not Found' }
    $Package = Join-Path $Work 'package'
    New-Item -ItemType Directory (Join-Path $Package 'speech') -Force | Out-Null
    Copy-Item $WhisperBin (Join-Path $Package 'speech/whisper-cli.exe')
    Copy-Item (Join-Path $Work 'whisper.cpp-1.9.5/LICENSE') (Join-Path $Package 'speech/Whisper-LICENSE.txt')
    Copy-Item licenses (Join-Path $Package 'licenses') -Recurse
    Copy-Item (Join-Path $Root 'contrib/run-windows.ps1') $Package
    if ($LegacyGo) {
        $ModuleLicenses = Join-Path $Package 'licenses/go-modules'
        New-Item -ItemType Directory $ModuleLicenses -Force | Out-Null
        $LegacyGoDir = Join-Path $Root 'legacy-go'
        $LegacyWeb = Join-Path $LegacyGoDir 'web'
        if (Test-Path $LegacyWeb) { Remove-Item $LegacyWeb -Recurse -Force }
        Copy-Item (Join-Path $Root 'web') $LegacyWeb -Recurse
        Push-Location $LegacyGoDir
        try {
            foreach ($Module in (& go list -m -f '{{.Path}}|{{.Dir}}' all)) {
                $Parts = $Module -split '\|', 2
                if ($Parts.Count -eq 2 -and $Parts[1]) {
                    foreach ($License in Get-ChildItem $Parts[1] -File | Where-Object { $_.Name -match '^(LICENSE|COPYING|NOTICE)' }) {
                        $Name = ($Parts[0] -replace '[^a-zA-Z0-9.-]', '_') + '_' + $License.Name
                        Copy-Item $License.FullName (Join-Path $ModuleLicenses $Name)
                    }
                }
            }
            $env:CGO_ENABLED = '0'
            $env:GOARCH = $Architecture
            go build -trimpath -ldflags '-s -w' -o (Join-Path $Package 'fastcontrol.exe') .
            if ($LASTEXITCODE -ne 0) { throw 'Legacy Go Relay Build Failed' }
        } finally {
            Pop-Location
            if (Test-Path $LegacyWeb) { Remove-Item $LegacyWeb -Recurse -Force }
        }
    } else {
        if (-not (Test-Path (Join-Path $DepsDir 'openssl/lib/libssl.lib')) -or -not (Test-Path (Join-Path $DepsDir 'webview2/lib/WebView2LoaderStatic.lib'))) {
            & (Join-Path $Root 'scripts/setup-win-deps.ps1') -DepsDir $DepsDir -Architecture $Architecture
            if ($LASTEXITCODE -ne 0) { throw 'Windows Dependency Setup Failed' }
        }
        $RelayBuild = Join-Path $Work 'build-c17'
        $DepsCMake = $DepsDir -replace '\\', '/'
        $GeneratorArgs = @()
        if ((Get-Command ninja -ErrorAction SilentlyContinue) -and (Get-Command clang-cl -ErrorAction SilentlyContinue)) {
            $GeneratorArgs = @('-G', 'Ninja', '-DCMAKE_C_COMPILER=clang-cl', '-DCMAKE_CXX_COMPILER=clang-cl')
        } else {
            $GeneratorArgs = @('-A', $CMakeArchitecture, '-T', 'ClangCL')
        }
        cmake -S $Root -B $RelayBuild @GeneratorArgs `
            -DCMAKE_BUILD_TYPE=Release `
            -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
            "-DFC_WIN_DEPS_DIR=$DepsCMake"
        if ($LASTEXITCODE -ne 0) { throw 'C17 Relay Configure Failed' }
        cmake --build $RelayBuild --config Release --target fastcontrol --parallel 4
        if ($LASTEXITCODE -ne 0) { throw 'C17 Relay Build Failed' }
        $BuiltExe = Join-Path $RelayBuild 'fastcontrol.exe'
        if (-not (Test-Path $BuiltExe)) { $BuiltExe = Join-Path $RelayBuild 'Release/fastcontrol.exe' }
        if (-not (Test-Path $BuiltExe)) { throw 'Built fastcontrol.exe Not Found' }
        Copy-Item $BuiltExe (Join-Path $Package 'fastcontrol.exe')
    }
    if ($PfxPath -or $Thumbprint) {
        $SignArgs = @{ Path = (Join-Path $Package 'fastcontrol.exe') }
        if ($PfxPath) { $SignArgs.PfxPath = $PfxPath }
        if ($Thumbprint) { $SignArgs.Thumbprint = $Thumbprint }
        & (Join-Path $Root 'scripts/sign-windows.ps1') @SignArgs
        if ($LASTEXITCODE -ne 0) { throw 'Authenticode Signing Failed' }
    }
    & (Join-Path $Package 'speech/whisper-cli.exe') --version
    if ($LASTEXITCODE -ne 0) { throw 'Packaged Speech Runtime Failed' }
    & (Join-Path $Package 'fastcontrol.exe') -speech-status
    if ($LASTEXITCODE -ne 0) { throw 'Packaged Relay Failed' }
    foreach ($Executable in @((Join-Path $Package 'fastcontrol.exe'), (Join-Path $Package 'speech/whisper-cli.exe'))) {
        $Dependencies = Get-PEDependencies $Executable
        if ($Dependencies | Where-Object { $_ -match '^(MSVCP|VCRUNTIME|ucrtbase|libomp|ggml|whisper|libssl|libcrypto|zlib|sqlite)' }) { throw "Unbundled Runtime Dependency in $Executable" }
        Write-Host "Verified $Architecture Dependencies: $($Dependencies -join ', ')"
    }
    $Asset = Join-Path $Destination $AssetName
    Compress-Archive -Path (Join-Path $Package '*') -DestinationPath $Asset -Force
    $Hash = (Get-FileHash $Asset -Algorithm SHA256).Hash.ToLowerInvariant()
    "$Hash  $AssetName" | Set-Content (Join-Path $Destination $ChecksumName) -Encoding ascii
} finally { Remove-Item $Work -Recurse -Force }
