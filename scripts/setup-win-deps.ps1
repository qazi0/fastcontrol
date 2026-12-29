param(
    [string]$DepsDir = "C:\fc-deps",
    [string]$WorkDir = "C:\fc-work",
    [ValidateSet('arm64','amd64')][string]$Architecture,
    [string]$VsVarsBat = "",
    [string]$ClangClDir = "",
    [string]$CMakeBinDir = "",
    [int]$Jobs = [Environment]::ProcessorCount,
    [switch]$Force
)

$ProgressPreference = "SilentlyContinue"
$ErrorActionPreference = "Stop"

$NativeArch = switch ([Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString()) {
    "Arm64" { "arm64" }
    "X64"   { "amd64" }
    default { throw "Unsupported Windows architecture" }
}
if (-not $Architecture) { $Architecture = $NativeArch }
$VsArchArg = if ($Architecture -eq "arm64") { "arm64" } else { "x64" }
$OpenSslTarget = if ($Architecture -eq "arm64") { "VC-WIN64-ARM" } else { "VC-WIN64A" }
$ExpectedPeMachine = if ($Architecture -eq "arm64") { 0xaa64 } else { 0x8664 }
$CMakeArchName = if ($Architecture -eq "arm64") { "ARM64" } else { "x64" }

# Pinned upstream sources and verified SHA-256 digests
$OpenSslVer    = "3.5.10"
$OpenSslUrl    = "https://github.com/openssl/openssl/releases/download/openssl-$OpenSslVer/openssl-$OpenSslVer.tar.gz"
$OpenSslSha256 = "809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03"

$ZlibVer       = "1.3.1"
$ZlibUrl       = "https://github.com/madler/zlib/releases/download/v$ZlibVer/zlib-$ZlibVer.tar.gz"
$ZlibSha256    = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"

$SqliteVer     = "3550000"
$SqliteUrl     = "https://www.sqlite.org/2026/sqlite-amalgamation-$SqliteVer.zip"
$SqliteSha256  = "c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782"

$PerlUrl       = "https://github.com/StrawberryPerl/Perl-Dist-Strawberry/releases/download/SP_54021_64bit_UCRT/strawberry-perl-5.40.2.1-64bit-portable.zip"
$PerlSha256    = "7707700d5ad027773b775134fe48cd9610abf221433fcfb68c8eb0ec9c6fde8c"

$JomUrl        = "https://master.qt.io/official_releases/jom/jom_1_1_4.zip"
$JomSha256     = "d533c1ef49214229681e90196ed2094691e8c4a0a0bef0b2c901debcb562682b"

$WebView2Ver    = "1.0.4443.33"
$WebView2Url    = "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/$WebView2Ver/microsoft.web.webview2.$WebView2Ver.nupkg"
$WebView2Sha256 = "a570cb0767db31c525040c4f889aa32cedbd71ff92d5fc2e0e98b85f9530d44b"

if ($Jobs -lt 1) { $Jobs = 4 }

# Auto-discover Visual Studio vcvarsall.bat via vswhere
$VsInstallPath = ""
$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $VsWhere) {
    $VsInstallPath = (& $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
    if (-not $VsInstallPath) {
        $VsInstallPath = (& $VsWhere -latest -products * -property installationPath | Select-Object -First 1)
    }
}
if (-not $VsVarsBat) {
    $Candidates = @()
    if ($VsInstallPath) {
        $Candidates += (Join-Path $VsInstallPath "VC\Auxiliary\Build\vcvarsall.bat")
        $Candidates += (Join-Path $VsInstallPath "VC\Auxiliary\Build\vcvars64.bat")
    }
    $Candidates += "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"
    $Candidates += "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
    $Candidates += "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
    foreach ($c in $Candidates) {
        if ($c -and (Test-Path $c)) { $VsVarsBat = $c; break }
    }
}
if (-not $VsVarsBat -or -not (Test-Path $VsVarsBat)) {
    throw "vcvarsall.bat / vcvars64.bat not found"
}
$VsVarsCall = if ($VsVarsBat -like "*vcvarsall.bat") { "`"$VsVarsBat`" $VsArchArg" } else { "`"$VsVarsBat`"" }

# Auto-discover clang-cl.exe
if (-not $ClangClDir) {
    $cmd = Get-Command clang-cl.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        $ClangClDir = Split-Path $cmd.Source -Parent
    } else {
        $LlvmCandidates = @()
        if ($VsInstallPath) {
            if ($Architecture -eq "arm64") { $LlvmCandidates += (Join-Path $VsInstallPath "VC\Tools\Llvm\ARM64\bin") }
            $LlvmCandidates += (Join-Path $VsInstallPath "VC\Tools\Llvm\x64\bin")
            $LlvmCandidates += (Join-Path $VsInstallPath "VC\Tools\Llvm\bin")
        }
        $LlvmCandidates += "C:\Program Files\LLVM\bin"
        $LlvmCandidates += "C:\mingw64\bin"
        foreach ($d in $LlvmCandidates) {
            if ($d -and (Test-Path (Join-Path $d "clang-cl.exe"))) { $ClangClDir = $d; break }
        }
    }
}
if (-not $ClangClDir -or -not (Test-Path (Join-Path $ClangClDir "clang-cl.exe"))) {
    throw "clang-cl.exe not found; install LLVM or Visual Studio ClangCL component"
}

# Auto-discover cmake.exe
if (-not $CMakeBinDir) {
    $cmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        $CMakeBinDir = Split-Path $cmd.Source -Parent
    } elseif (Test-Path "C:\Program Files\CMake\bin\cmake.exe") {
        $CMakeBinDir = "C:\Program Files\CMake\bin"
    } elseif ($VsInstallPath -and (Test-Path (Join-Path $VsInstallPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"))) {
        $CMakeBinDir = Join-Path $VsInstallPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
    }
}
if (-not $CMakeBinDir -or -not (Test-Path (Join-Path $CMakeBinDir "cmake.exe"))) {
    throw "cmake.exe not found"
}

$NinjaDir = ""
$ninjaCmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
if ($ninjaCmd) {
    $NinjaDir = Split-Path $ninjaCmd.Source -Parent
} elseif ($VsInstallPath -and (Test-Path (Join-Path $VsInstallPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"))) {
    $NinjaDir = Join-Path $VsInstallPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
}
$NasmDir = ""
$nasmCmd = Get-Command nasm.exe -ErrorAction SilentlyContinue
if ($nasmCmd) {
    $NasmDir = Split-Path $nasmCmd.Source -Parent
} elseif (Test-Path "C:\Program Files\NASM\nasm.exe") {
    $NasmDir = "C:\Program Files\NASM"
}
$OpenSslAsmFlag = if ($Architecture -eq "amd64" -and -not $NasmDir) { "no-asm" } else { "" }
$ExtraPath = @($ClangClDir, $CMakeBinDir, $NinjaDir, $NasmDir) | Where-Object { $_ } | Select-Object -Unique
$ExtraPathStr = $ExtraPath -join ";"
$HasNinja = [bool]$NinjaDir
Write-Host "Using arch=$Architecture vcvars=$VsVarsBat clang-cl=$ClangClDir cmake=$CMakeBinDir ninja=$HasNinja nasm=$([bool]$NasmDir)"

$DlDir    = Join-Path $WorkDir "dl"
$ToolsDir = Join-Path $WorkDir "tools"
New-Item -ItemType Directory -Force -Path $DepsDir, $WorkDir, $DlDir, $ToolsDir | Out-Null

function Get-VerifiedFile {
    param(
        [string]$Url,
        [string]$DestPath,
        [string]$ExpectedSha256
    )
    if (Test-Path $DestPath) {
        $existing = (Get-FileHash $DestPath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($existing -eq $ExpectedSha256) {
            return
        }
        Remove-Item -Force $DestPath
    }
    Write-Host "Downloading $Url -> $DestPath"
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    & curl.exe -sSL --fail -o $DestPath $Url
    $rc = $LASTEXITCODE
    $ErrorActionPreference = $prev
    if ($rc -ne 0) {
        throw "Download failed ($rc): $Url"
    }
    $actual = (Get-FileHash $DestPath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $ExpectedSha256) {
        Remove-Item -Force $DestPath -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch for $DestPath (expected $ExpectedSha256, got $actual)"
    }
}

function Invoke-BatchScript {
    param(
        [string]$BatPath,
        [string]$LogPath,
        [string]$StepName
    )
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    cmd.exe /c """$BatPath"" > ""$LogPath"" 2>&1"
    $rc = $LASTEXITCODE
    $ErrorActionPreference = $prev
    if ($rc -ne 0) {
        Write-Host "=== $StepName FAILED (exit $rc) ==="
        if (Test-Path $LogPath) {
            Get-Content $LogPath | Select-Object -Last 45 | ForEach-Object { Write-Host $_ }
        }
        throw "$StepName failed with exit code $rc"
    }
}

function Get-PEImportDlls {
    param([string]$ExePath)
    $Bytes = [IO.File]::ReadAllBytes($ExePath)
    $PE = [BitConverter]::ToInt32($Bytes, 60)
    $Machine = [BitConverter]::ToUInt16($Bytes, $PE + 4)
    if ($Machine -ne $ExpectedPeMachine) {
        throw "Expected $Architecture PE image (0x$($ExpectedPeMachine.ToString('x4'))), got 0x$($Machine.ToString('x4'))"
    }
    $Count = [BitConverter]::ToUInt16($Bytes, $PE + 6)
    $OptionalSize = [BitConverter]::ToUInt16($Bytes, $PE + 20)
    $Optional = $PE + 24
    $Sections = for ($i = 0; $i -lt $Count; $i++) {
        $At = $Optional + $OptionalSize + 40 * $i
        [PSCustomObject]@{
            Size = [Math]::Max([BitConverter]::ToUInt32($Bytes, $At + 8), [BitConverter]::ToUInt32($Bytes, $At + 16))
            RVA  = [BitConverter]::ToUInt32($Bytes, $At + 12)
            Raw  = [BitConverter]::ToUInt32($Bytes, $At + 20)
        }
    }
    $ToOffset = {
        param([uint32]$RVA)
        foreach ($s in $Sections) {
            if ($RVA -ge $s.RVA -and $RVA -lt $s.RVA + $s.Size) {
                return [int]($s.Raw + $RVA - $s.RVA)
            }
        }
        throw "Invalid PE RVA 0x$($RVA.ToString('x8'))"
    }
    $ImportRVA = [BitConverter]::ToUInt32($Bytes, $Optional + 120)
    if ($ImportRVA -eq 0) { return @() }
    $At = & $ToOffset $ImportRVA
    $Dlls = @()
    while ([BitConverter]::ToUInt32($Bytes, $At + 12) -ne 0) {
        $NameOff = & $ToOffset ([BitConverter]::ToUInt32($Bytes, $At + 12))
        $End = $NameOff
        while ($Bytes[$End] -ne 0) { $End++ }
        $Dlls += [Text.Encoding]::ASCII.GetString($Bytes, $NameOff, $End - $NameOff)
        $At += 20
    }
    return $Dlls
}

# 1. Provision zlib 1.3.1 static /MT x64
$ZlibPrefix = Join-Path $DepsDir "zlib"
if ($Force -or -not (Test-Path (Join-Path $ZlibPrefix "lib\zlibstatic.lib"))) {
    Write-Host "[1/4] Building zlib $ZlibVer static /MT x64..."
    $ZlibTgz = Join-Path $DlDir "zlib-$ZlibVer.tar.gz"
    Get-VerifiedFile -Url $ZlibUrl -DestPath $ZlibTgz -ExpectedSha256 $ZlibSha256

    $ZlibWork = Join-Path $WorkDir "build-zlib"
    if (Test-Path $ZlibWork) { Remove-Item -Recurse -Force $ZlibWork }
    New-Item -ItemType Directory -Force -Path $ZlibWork | Out-Null
    & tar.exe -xzf $ZlibTgz -C $ZlibWork
    if ($LASTEXITCODE -ne 0) { throw "tar extract failed for zlib" }

    $ZlibSrc = Join-Path $ZlibWork "zlib-$ZlibVer"
    $ZlibBld = Join-Path $ZlibWork "build"
    $ZlibGen = if ($HasNinja) {
        "-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl"
    } else {
        "-A $CMakeArchName -T ClangCL"
    }
    $ZlibBat = Join-Path $ZlibWork "build.bat"
    @"
@echo off
call $VsVarsCall >nul
set "PATH=$ExtraPathStr;%PATH%"
cmake -S "$ZlibSrc" -B "$ZlibBld" $ZlibGen -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DZLIB_BUILD_EXAMPLES=OFF
if errorlevel 1 exit /b 1
cmake --build "$ZlibBld" --config Release --target zlibstatic -j $Jobs
"@ | Set-Content -Path $ZlibBat -Encoding ascii

    Invoke-BatchScript -BatPath $ZlibBat -LogPath (Join-Path $ZlibWork "build.log") -StepName "zlib build"

    if (Test-Path $ZlibPrefix) { Remove-Item -Recurse -Force $ZlibPrefix }
    New-Item -ItemType Directory -Force -Path (Join-Path $ZlibPrefix "include"), (Join-Path $ZlibPrefix "lib") | Out-Null
    Copy-Item (Join-Path $ZlibSrc "zlib.h") (Join-Path $ZlibPrefix "include\zlib.h") -Force
    Copy-Item (Join-Path $ZlibBld "zconf.h") (Join-Path $ZlibPrefix "include\zconf.h") -Force
    $ZlibLib = Join-Path $ZlibBld "zlibstatic.lib"
    if (-not (Test-Path $ZlibLib)) { $ZlibLib = Join-Path $ZlibBld "Release\zlibstatic.lib" }
    Copy-Item $ZlibLib (Join-Path $ZlibPrefix "lib\zlibstatic.lib") -Force
}
Write-Host "zlib ready: $(Join-Path $ZlibPrefix 'lib\zlibstatic.lib')"

# 2. Provision SQLite3 amalgamation + static /MT x64 lib
$SqlitePrefix = Join-Path $DepsDir "sqlite3"
if ($Force -or -not (Test-Path (Join-Path $SqlitePrefix "lib\sqlite3.lib")) -or -not (Test-Path (Join-Path $SqlitePrefix "sqlite3.c"))) {
    Write-Host "[2/4] Building SQLite3 $SqliteVer static /MT x64..."
    $SqliteZip = Join-Path $DlDir "sqlite-amalgamation-$SqliteVer.zip"
    Get-VerifiedFile -Url $SqliteUrl -DestPath $SqliteZip -ExpectedSha256 $SqliteSha256

    $SqliteWork = Join-Path $WorkDir "build-sqlite3"
    if (Test-Path $SqliteWork) { Remove-Item -Recurse -Force $SqliteWork }
    New-Item -ItemType Directory -Force -Path $SqliteWork | Out-Null
    & tar.exe -xf $SqliteZip -C $SqliteWork
    if ($LASTEXITCODE -ne 0) { throw "tar extract failed for sqlite3" }

    $SqliteSrc = (Get-ChildItem $SqliteWork -Directory | Select-Object -First 1).FullName
    if (Test-Path $SqlitePrefix) { Remove-Item -Recurse -Force $SqlitePrefix }
    New-Item -ItemType Directory -Force -Path (Join-Path $SqlitePrefix "include"), (Join-Path $SqlitePrefix "lib") | Out-Null
    Copy-Item (Join-Path $SqliteSrc "sqlite3.h"), (Join-Path $SqliteSrc "sqlite3.c"), (Join-Path $SqliteSrc "sqlite3ext.h") $SqlitePrefix -Force
    Copy-Item (Join-Path $SqliteSrc "sqlite3.h"), (Join-Path $SqliteSrc "sqlite3ext.h") (Join-Path $SqlitePrefix "include") -Force

    $SqliteBat = Join-Path $SqliteWork "build.bat"
    @"
@echo off
call $VsVarsCall >nul
set "PATH=$ExtraPathStr;%PATH%"
clang-cl /nologo /c /MT /O2 /DNDEBUG /DSQLITE_THREADSAFE=1 /DSQLITE_ENABLE_FTS5 /w "$SqlitePrefix\sqlite3.c" /Fo:"$SqliteWork\sqlite3.obj"
if errorlevel 1 exit /b 1
lib /nologo /OUT:"$SqlitePrefix\lib\sqlite3.lib" "$SqliteWork\sqlite3.obj"
"@ | Set-Content -Path $SqliteBat -Encoding ascii

    Invoke-BatchScript -BatPath $SqliteBat -LogPath (Join-Path $SqliteWork "build.log") -StepName "sqlite3 build"
}
Write-Host "sqlite3 ready: $(Join-Path $SqlitePrefix 'lib\sqlite3.lib')"

# 3. Provision OpenSSL 3.5.10 static /MT x64 (built from official upstream source)
$OpenSslPrefix = Join-Path $DepsDir "openssl"
if ($Force -or -not (Test-Path (Join-Path $OpenSslPrefix "lib\libssl.lib")) -or -not (Test-Path (Join-Path $OpenSslPrefix "lib\libcrypto.lib"))) {
    Write-Host "[3/4] Building OpenSSL $OpenSslVer static /MT x64..."
    $OpenSslTgz = Join-Path $DlDir "openssl-$OpenSslVer.tar.gz"
    Get-VerifiedFile -Url $OpenSslUrl -DestPath $OpenSslTgz -ExpectedSha256 $OpenSslSha256

    $PerlDir = Join-Path $ToolsDir "perl"
    if (-not (Test-Path (Join-Path $PerlDir "perl\bin\perl.exe"))) {
        $PerlZip = Join-Path $DlDir "strawberry-perl-portable.zip"
        Get-VerifiedFile -Url $PerlUrl -DestPath $PerlZip -ExpectedSha256 $PerlSha256
        New-Item -ItemType Directory -Force -Path $PerlDir | Out-Null
        & tar.exe -xf $PerlZip -C $PerlDir
        if ($LASTEXITCODE -ne 0) { throw "tar extract failed for Strawberry Perl" }
    }

    $JomDir = Join-Path $ToolsDir "jom"
    if (-not (Test-Path (Join-Path $JomDir "jom.exe"))) {
        $JomZip = Join-Path $DlDir "jom_1_1_4.zip"
        Get-VerifiedFile -Url $JomUrl -DestPath $JomZip -ExpectedSha256 $JomSha256
        New-Item -ItemType Directory -Force -Path $JomDir | Out-Null
        & tar.exe -xf $JomZip -C $JomDir
        if ($LASTEXITCODE -ne 0) { throw "tar extract failed for jom" }
    }

    $OpenSslWork = Join-Path $WorkDir "build-openssl"
    if (Test-Path $OpenSslWork) { Remove-Item -Recurse -Force $OpenSslWork }
    New-Item -ItemType Directory -Force -Path $OpenSslWork | Out-Null
    & tar.exe -xzf $OpenSslTgz -C $OpenSslWork
    if ($LASTEXITCODE -ne 0) { throw "tar extract failed for OpenSSL" }

    $OpenSslSrc = Join-Path $OpenSslWork "openssl-$OpenSslVer"
    $OpenSslPrefixFwd = $OpenSslPrefix -replace "\\", "/"
    $OpenSslBat = Join-Path $OpenSslWork "build.bat"
    @"
@echo off
call $VsVarsCall >nul
set "PATH=$JomDir;$PerlDir\perl\bin;$ExtraPathStr;%PATH%"
set "CL=/FS"
cd /d "$OpenSslSrc"
perl Configure $OpenSslTarget $OpenSslAsmFlag no-shared no-tests no-docs no-apps no-legacy no-makedepend --prefix=$OpenSslPrefixFwd --openssldir=$OpenSslPrefixFwd/ssl
if errorlevel 1 exit /b 1
jom -j $Jobs build_libs
if errorlevel 1 exit /b 1
nmake install_dev
"@ | Set-Content -Path $OpenSslBat -Encoding ascii

    Invoke-BatchScript -BatPath $OpenSslBat -LogPath (Join-Path $OpenSslWork "build.log") -StepName "OpenSSL build"
}
Write-Host "OpenSSL ready: $(Join-Path $OpenSslPrefix 'lib\libssl.lib')"

# 4. Provision Microsoft.Web.WebView2 static /MT loader + header (zero external DLLs)
$WebView2Prefix = Join-Path $DepsDir "webview2"
if ($Force -or -not (Test-Path (Join-Path $WebView2Prefix "lib\WebView2LoaderStatic.lib")) -or -not (Test-Path (Join-Path $WebView2Prefix "include\WebView2.h"))) {
    Write-Host "[4/5] Provisioning WebView2 $WebView2Ver static /MT loader ($VsArchArg)..."
    $Wv2Pkg = Join-Path $DlDir "microsoft.web.webview2.$WebView2Ver.nupkg"
    Get-VerifiedFile -Url $WebView2Url -DestPath $Wv2Pkg -ExpectedSha256 $WebView2Sha256

    $Wv2Work = Join-Path $WorkDir "extract-webview2"
    if (Test-Path $Wv2Work) { Remove-Item -Recurse -Force $Wv2Work }
    New-Item -ItemType Directory -Force -Path $Wv2Work | Out-Null
    & tar.exe -xf $Wv2Pkg -C $Wv2Work
    if ($LASTEXITCODE -ne 0) { throw "tar extract failed for WebView2 nupkg" }

    $Wv2Hdr = Join-Path $Wv2Work "build\native\include\WebView2.h"
    $Wv2Lib = Join-Path $Wv2Work "build\native\$VsArchArg\WebView2LoaderStatic.lib"
    if (-not (Test-Path $Wv2Hdr) -or -not (Test-Path $Wv2Lib)) {
        throw "WebView2 static header or library missing for $VsArchArg"
    }
    if (Test-Path $WebView2Prefix) { Remove-Item -Recurse -Force $WebView2Prefix }
    New-Item -ItemType Directory -Force -Path (Join-Path $WebView2Prefix "include"), (Join-Path $WebView2Prefix "lib") | Out-Null
    Copy-Item $Wv2Hdr (Join-Path $WebView2Prefix "include\WebView2.h") -Force
    Copy-Item $Wv2Lib (Join-Path $WebView2Prefix "lib\WebView2LoaderStatic.lib") -Force
}
Write-Host "WebView2 ready: $(Join-Path $WebView2Prefix 'lib\WebView2LoaderStatic.lib')"

# 5. Link and run end-to-end static /MT verification binary
Write-Host "[5/5] Verifying static /MT linking across OpenSSL + zlib + SQLite3 + D3D11 + Winsock2..."
$VerifyDir = Join-Path $WorkDir "verify-deps"
if (Test-Path $VerifyDir) { Remove-Item -Recurse -Force $VerifyDir }
New-Item -ItemType Directory -Force -Path $VerifyDir | Out-Null

@'
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <zlib.h>
#include <sqlite3.h>

static atomic_int g_ok = 0;

int main(void) {
    atomic_fetch_add(&g_ok, 1);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return 2;
    SSL_CTX_free(ctx);

    unsigned char rnd[16];
    if (RAND_bytes(rnd, sizeof(rnd)) != 1) return 3;

    unsigned char digest[32];
    unsigned int dlen = 0;
    if (EVP_Digest("fastcontrol", 11, digest, &dlen, EVP_sha256(), NULL) != 1 || dlen != 32) return 4;

    uLongf zlen = compressBound(11);
    unsigned char zbuf[64];
    if (compress2(zbuf, &zlen, (const Bytef *)"fastcontrol", 11, Z_BEST_SPEED) != Z_OK) return 5;

    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 6;
    if (sqlite3_exec(db, "CREATE TABLE t(x INT); INSERT INTO t VALUES (42);", NULL, NULL, NULL) != SQLITE_OK) return 7;
    sqlite3_close(db);

    printf("VERIFY_OK atomic=%d openssl=%s zlib=%s sqlite=%s d3d11_desc=%zu\n",
           atomic_load(&g_ok), OpenSSL_version(OPENSSL_VERSION), zlibVersion(),
           sqlite3_libversion(), sizeof(D3D11_TEXTURE2D_DESC));
    WSACleanup();
    return 0;
}
'@ | Set-Content -Path (Join-Path $VerifyDir "verify.c") -Encoding ascii

$VerifyExe = Join-Path $VerifyDir "verify.exe"
$VerifyBat = Join-Path $VerifyDir "build.bat"
@"
@echo off
call $VsVarsCall >nul
set "PATH=$ExtraPathStr;%PATH%"
clang-cl /nologo /std:c17 /MT /O2 /W4 /WX /I"$OpenSslPrefix\include" /I"$ZlibPrefix\include" /I"$SqlitePrefix\include" "$VerifyDir\verify.c" /Fe:"$VerifyExe" /link "$OpenSslPrefix\lib\libssl.lib" "$OpenSslPrefix\lib\libcrypto.lib" "$ZlibPrefix\lib\zlibstatic.lib" "$SqlitePrefix\lib\sqlite3.lib" ws2_32.lib crypt32.lib advapi32.lib user32.lib gdi32.lib bcrypt.lib d3d11.lib dxgi.lib
"@ | Set-Content -Path $VerifyBat -Encoding ascii

Invoke-BatchScript -BatPath $VerifyBat -LogPath (Join-Path $VerifyDir "build.log") -StepName "verify link"

$runOut = & $VerifyExe
if ($LASTEXITCODE -ne 0) {
    throw "verify.exe failed with exit code $LASTEXITCODE"
}
Write-Host $runOut

$Imports = Get-PEImportDlls -ExePath $VerifyExe
Write-Host "PE Imports: $($Imports -join ', ')"
$BadImports = $Imports | Where-Object { $_ -match '^(VCRUNTIME|MSVCP|MSVCR|ucrtbase|api-ms-win-crt|libssl|libcrypto|zlib|sqlite)' }
if ($BadImports) {
    throw "Disallowed external DLL dependencies detected: $($BadImports -join ', ')"
}
Write-Host "ALL STATIC /MT DEPENDENCIES VERIFIED CLEAN."
