# Build (Qt 5.14.2 + MinGW 7.3.0). Usage:
#   .\build.ps1                 # release build: build\Release\release\iSCSITarget.exe
#   .\build.ps1 -Clean          # rebuild from scratch
#   .\build.ps1 -Deploy         # + Qt DLLs next to the exe, to run it without Qt on PATH
#   .\build.ps1 -Installer      # + build\installer\iscsitarget-setup-<version>.exe (NSIS)
#                               #   + iscsitarget-src-<version>.zip (GPL: source of exactly this build)
#                               #   + Qt 5.14.2 qtbase/qtsvg source archives (LGPL)
#                               #   + SHA256SUMS.txt
#   .\build.ps1 -Installer -Dirty  # test installer from uncommitted code, no source archive
#   .\build.ps1 -Installer -Sign
#                               # + Authenticode signature by Azure Artifact Signing through
#                               #   ..\_ms_signing\sign.cmd (run ..\_ms_signing\login.cmd first)
# Version: src\version.h. NSIS: pacman -S mingw-w64-x86_64-nsis
param([switch]$Clean, [switch]$Deploy, [switch]$Installer, [switch]$Sign, [switch]$Dirty,
      [string]$SigningTools = "", [int]$Jobs = 8)
# "Continue": compilers write warnings to stderr; failures are detected via $LASTEXITCODE.
$ErrorActionPreference = "Continue"
$root = $PSScriptRoot
if (-not $SigningTools) { $SigningTools = Join-Path (Split-Path $root) "_ms_signing" }
$qt = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64"
$env:PATH = "$qt\bin;C:\Qt\Qt5.14.2\Tools\mingw730_64\bin;$env:PATH"

# Signing set-up first, so that a missing tool fails before the build.
if ($Sign) {
    $Installer = $true
    $signCmd = Join-Path $SigningTools "sign.cmd"
    if (-not (Test-Path $signCmd)) { throw "signing script not found: $signCmd" }
}
function Invoke-Sign([string[]]$files) {
    & $signCmd -Description "iSCSI Target Server" @files
    if ($LASTEXITCODE -ne 0) { throw "signing failed (signed in? $SigningTools\login.cmd)" }
}

$version = Get-Content (Join-Path $root "src\version.h") -Raw
$maj = [regex]::Match($version, 'MAJOR (\d+)').Groups[1].Value
$min = [regex]::Match($version, 'MINOR (\d+)').Groups[1].Value
$pat = [regex]::Match($version, 'PATCH (\d+)').Groups[1].Value
$vstr = [regex]::Match($version, 'VERSION_STR\s+"([^"]+)"').Groups[1].Value
if (-not $vstr) { throw "src\version.h: version not found" }

if ($Dirty -and $Sign) { throw "-Dirty is for test builds: a signed release needs committed code" }
if ($Installer -and -not $Dirty -and (Test-Path (Join-Path $root ".git"))) {
    # GPL: the source archive must match the installer. Untracked files (local configs) do not
    # go into the archive, so only tracked changes count.
    if (& git -C $root status --porcelain --untracked-files=no) {
        throw "uncommitted changes: commit first, the source archive would not match the installer"
    }
}

$build = Join-Path $root "build\Release"
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
New-Item -ItemType Directory -Force $build | Out-Null
# qmake's windres rule depends only on the .rc, not on version.h / the manifest / the icon:
# drop the resource object so the exe always gets the current version.
Remove-Item (Join-Path $build "release\*_res.o") -Force -ErrorAction SilentlyContinue

Push-Location $build
try {
    & qmake (Join-Path $root "iSCSITarget.pro") "CONFIG+=release"
    if ($LASTEXITCODE -ne 0) { throw "qmake failed" }
    & mingw32-make "-j$Jobs" release
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
} finally { Pop-Location }
$bin = Join-Path $build "release"
$exe = Join-Path $bin "iSCSITarget.exe"
Write-Host "built: $exe ($vstr)"

# Runtime set (windeployqt 5.14 is unreliable with MinGW builds): explicit list.
# Qt5Svg + qsvg: the combo box arrow in the style sheet is an SVG.
$runtime = @(
    @("$qt\bin\Qt5Core.dll", ""), @("$qt\bin\Qt5Gui.dll", ""), @("$qt\bin\Qt5Widgets.dll", ""),
    @("$qt\bin\Qt5Network.dll", ""), @("$qt\bin\Qt5Concurrent.dll", ""), @("$qt\bin\Qt5Svg.dll", ""),
    @("$qt\bin\libgcc_s_seh-1.dll", ""), @("$qt\bin\libstdc++-6.dll", ""), @("$qt\bin\libwinpthread-1.dll", ""),
    @("$qt\plugins\platforms\qwindows.dll", "platforms"),
    @("$qt\plugins\styles\qwindowsvistastyle.dll", "styles"),
    @("$qt\plugins\imageformats\qsvg.dll", "imageformats"),
    @("$qt\plugins\imageformats\qico.dll", "imageformats"))
function Copy-Runtime([string]$dest) {
    foreach ($p in $runtime) {
        $d = if ($p[1]) { Join-Path $dest $p[1] } else { $dest }
        New-Item -ItemType Directory -Force $d | Out-Null
        Copy-Item $p[0] $d -Force
    }
}
if ($Deploy) {
    Copy-Runtime $bin
    Write-Host "deployed Qt runtime into $bin"
}

if ($Installer) {
    $stage = Join-Path $root "build\stage"
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Force "$stage\licenses" | Out-Null
    Copy-Item $exe $stage
    Copy-Runtime $stage
    if ($Sign) { Invoke-Sign @("$stage\iSCSITarget.exe") }

    $utf8bom = New-Object System.Text.UTF8Encoding $true
    [IO.File]::WriteAllText("$stage\README.txt", (Get-Content (Join-Path $root "installer\README.txt") -Raw -Encoding UTF8), $utf8bom)
    Copy-Item (Join-Path $root "installer\THIRD_PARTY.txt") "$stage\licenses"
    Copy-Item (Join-Path $root "LICENSE") "$stage\licenses\iSCSITarget-LICENSE.txt"
    Copy-Item (Join-Path $root "resources\licenses\*.txt") "$stage\licenses"
    # full MinGW license set, as shipped with the toolchain
    foreach ($d in "gcc", "mingw-w64", "winpthreads") {
        Copy-Item -Recurse "C:\Qt\Qt5.14.2\Tools\mingw730_64\licenses\$d" "$stage\licenses\mingw-licenses\$d"
    }

    $outDir = Join-Path $root "build\installer"
    New-Item -ItemType Directory -Force $outDir | Out-Null
    $setup = Join-Path $outDir "iscsitarget-setup-$vstr.exe"
    $makensis = "C:\msys64\mingw64\bin\makensis.exe"
    if (-not (Test-Path $makensis)) { throw "NSIS not found: pacman -S mingw-w64-x86_64-nsis" }
    $nsisSign = @()
    if ($Sign) { $nsisSign = @("/DSIGNCMD=$signCmd") } # uninstall.exe exists only inside makensis
    & $makensis -V2 -INPUTCHARSET UTF8 "/DVERSION=$maj.$min.$pat" "/DVERSION_STR=$vstr" "/DSTAGE=$stage" `
        "/DOUTFILE=$setup" @nsisSign (Join-Path $root "installer\iscsitarget.nsi")
    if ($LASTEXITCODE -ne 0) { throw "makensis failed" }
    if ($Sign) { Invoke-Sign @($setup) }
    Write-Host "installer: $setup ($([math]::Round((Get-Item $setup).Length / 1MB, 1)) MiB)"

    # GPL: the source archive of exactly this version is published next to the installer.
    # Internal files are left out by "export-ignore" in .gitattributes.
    $src = Join-Path $outDir "iscsitarget-src-$vstr.zip"
    $published = @($setup)
    if ($Dirty) {
        Remove-Item $src -Force -ErrorAction SilentlyContinue
        Write-Warning "-Dirty: test installer from uncommitted code, no source archive - do not publish"
    } else {
        & git -C $root archive --format=zip --prefix="iscsitarget-src-$vstr/" -o $src HEAD
        if ($LASTEXITCODE -ne 0) { throw "git archive failed" }
        Write-Host "source: $src"
        $published += $src
    }

    # LGPL: the source of the Qt libraries in the installer is offered next to it. Downloaded once
    # into build\qt-src (MD5 matches Qt's md5sums.txt; pinned here as SHA-256).
    $qtSrc = [ordered]@{
        "qtbase-everywhere-src-5.14.2.tar.xz" = "48B9E79220941665A9DD827548C6428F7AA3052CCBA8F4F7E039A94AA1D2B28A"
        "qtsvg-everywhere-src-5.14.2.tar.xz"  = "C7D7FAA01A3E7A6E4D38FAFCEC5529A488258218749779E6FA0E09A21173B5A1"
    }
    $qtCache = Join-Path $root "build\qt-src"
    New-Item -ItemType Directory -Force $qtCache | Out-Null
    foreach ($name in $qtSrc.Keys) {
        $cached = Join-Path $qtCache $name
        if (-not (Test-Path $cached)) {
            Write-Host "downloading $name"
            $ProgressPreference = 'SilentlyContinue'
            Invoke-WebRequest "https://download.qt.io/archive/qt/5.14/5.14.2/submodules/$name" -OutFile $cached -UserAgent "build-script"
        }
        if ((Get-FileHash $cached -Algorithm SHA256).Hash -ne $qtSrc[$name]) {
            Remove-Item $cached -Force
            throw "${name}: SHA-256 mismatch (deleted, run again)"
        }
        Copy-Item $cached $outDir -Force
        $published += (Join-Path $outDir $name)
    }

    $sums = foreach ($f in $published) {
        "{0}  {1}" -f (Get-FileHash $f -Algorithm SHA256).Hash.ToLower(), (Split-Path $f -Leaf)
    }
    [IO.File]::WriteAllLines((Join-Path $outDir "SHA256SUMS.txt"), [string[]]$sums)
    Write-Host "checksums: $(Join-Path $outDir 'SHA256SUMS.txt')"
}
