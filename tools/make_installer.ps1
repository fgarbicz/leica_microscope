# Builds the release, runs the tests and creates the Windows installer
# dist\DMImaging-Setup-<version>.exe (Inno Setup 6).
#   .\tools\make_installer.ps1
#   .\tools\make_installer.ps1 -SkipBuild      package the existing build
#   .\tools\make_installer.ps1 -Arch arm64     installer for Windows on ARM
#   .\tools\make_installer.ps1 -Iscc <path>    location of ISCC.exe
param(
    [ValidateSet('x64', 'arm64')][string]$Arch = 'x64',
    [switch]$SkipBuild,
    [string]$Iscc = ''
)
# native tools report failure through exit codes (some print harmless text to stderr,
# e.g. the image I/O test's deliberately corrupt files), so don't stop on stderr
$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $PSScriptRoot

# version from CMakeLists.txt (project(DMImaging VERSION x.y.z ...))
$cmakeLists = Get-Content (Join-Path $root 'CMakeLists.txt') -Raw
if ($cmakeLists -notmatch 'project\(DMImaging VERSION ([0-9.]+)') { throw 'version not found in CMakeLists.txt' }
$version = $Matches[1]
Write-Host "DM Imaging $version"

if (-not $SkipBuild) {
    # -Test runs all four test programs through ctest
    & (Join-Path $root 'build.ps1') -Config Release -Arch $Arch -Deploy -Test
    if (-not $? -or ($LASTEXITCODE -and $LASTEXITCODE -ne 0)) { throw 'build or tests failed' }
}
# the installer ships RELEASE_NOTES.md: it must not still call the version being packaged unreleased
$cmakeVersion = [regex]::Match((Get-Content (Join-Path $root 'CMakeLists.txt') -Raw), 'project\(DMImaging VERSION ([0-9.]+)').Groups[1].Value
if ($cmakeVersion -and (Select-String -Path (Join-Path $root 'RELEASE_NOTES.md') -Pattern "^## $([regex]::Escape($cmakeVersion)) \(unreleased\)" -Quiet)) {
    throw "RELEASE_NOTES.md still says '$cmakeVersion (unreleased)': put the release date in the heading first"
}
$bin = Join-Path $root $(if ($Arch -eq 'x64') { 'build\release\bin' } else { "build\release-$Arch\bin" })
if (-not (Test-Path (Join-Path $bin 'DMImaging.exe'))) { throw 'DMImaging.exe not found - build first' }

# stage the files that go into the installer
$stage = Join-Path $root 'build\package\app'
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null
robocopy $bin $stage /E /NFL /NDL /NJH /NJS /XF lmtests.exe enginetest.exe iotest.exe uitest.exe dmctest.exe vc_redist.*.exe *.ilk *.pdb *.exp *.lib | Out-Null
if ($LASTEXITCODE -ge 8) { throw 'copying the build failed' }
$global:LASTEXITCODE = 0

# Visual C++ runtime: Microsoft's redistributable installer (placed next to the
# executable by windeployqt), run silently by Setup; it does nothing if a current
# runtime is already installed
$redistName = "vc_redist.$Arch.exe"
$vcredist = Join-Path $bin $redistName
if (-not (Test-Path $vcredist)) { throw "$redistName not found in the build (windeployqt should place it there)" }
$redistStage = Join-Path $root 'build\package\redist'
if (Test-Path $redistStage) { Remove-Item $redistStage -Recurse -Force }
New-Item -ItemType Directory -Force $redistStage | Out-Null
Copy-Item $vcredist $redistStage -Force

# driver (the catalog is generated and signed on each PC by install_driver.ps1), documentation
New-Item -ItemType Directory -Force (Join-Path $stage 'driver') | Out-Null
Copy-Item (Join-Path $root 'driver\LeicaUsb3Cam.inf'), (Join-Path $root 'driver\install_driver.ps1') (Join-Path $stage 'driver')
Copy-Item (Join-Path $root 'docs') (Join-Path $stage 'docs') -Recurse
Copy-Item (Join-Path $root 'README.md'), (Join-Path $root 'RELEASE_NOTES.md') $stage

# user guide as HTML for the Start menu (needs Python with the 'markdown' package; else the .md is used)
# (the 'python' on PATH may be the Microsoft Store stub, so prefer a real install that has 'markdown')
$python = $null
foreach ($c in @("$env:USERPROFILE\devtools\python\python.exe", (Get-Command python -ErrorAction SilentlyContinue).Source)) {
    if ($c -and (Test-Path $c)) {
        & $c -c 'import markdown' 2>$null
        if ($LASTEXITCODE -eq 0) { $python = $c; break }
    }
}
# licence of DM Imaging, and the licenses of the libraries shipped with it (LGPL for Qt)
Copy-Item (Join-Path $root 'LICENSE') (Join-Path $stage 'LICENSE.txt')
Copy-Item (Join-Path $root 'THIRD_PARTY_NOTICES.md') $stage
# the licence is installed as LICENSE.txt on Windows, so the links in the installed documents follow it
foreach ($doc in 'THIRD_PARTY_NOTICES.md', 'README.md') {
    $docPath = Join-Path $stage $doc
    if (Test-Path $docPath) {
        $text = Get-Content $docPath -Raw -Encoding UTF8
        Set-Content -Path $docPath -Value ($text -replace '\]\(LICENSE\)', '](LICENSE.txt)') -Encoding UTF8 -NoNewline
    }
}
New-Item -ItemType Directory -Force (Join-Path $stage 'licenses') | Out-Null
Copy-Item (Join-Path $root 'licenses\*.txt') (Join-Path $stage 'licenses')

$guideHtml = Join-Path $stage 'docs\USER_GUIDE.html'
if ($python) { & $python (Join-Path $root 'tools\make_guide.py') (Join-Path $root 'docs\USER_GUIDE.md') $guideHtml }
if (-not (Test-Path $guideHtml)) {
    # (was: the .md copied under the .html name, which a browser shows as one unformatted block)
    Write-Warning 'HTML user guide not generated (no Python with the markdown package); shipping the guide as plain text in an HTML page'
    $md = Get-Content (Join-Path $root 'docs\USER_GUIDE.md') -Raw -Encoding UTF8
    $body = [System.Net.WebUtility]::HtmlEncode($md)
    $page = '<!doctype html><html><head><meta charset="utf-8"><title>DM Imaging user guide</title></head><body>' +
        '<pre style="white-space:pre-wrap;font:14px/1.5 Segoe UI,sans-serif;max-width:60em;margin:2em auto">' + $body + '</pre></body></html>'
    Set-Content -Path $guideHtml -Value $page -Encoding UTF8
}

# sanity checks: files the application cannot start without
foreach ($f in 'DMImaging.exe', 'Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Widgets.dll', 'platforms\qwindows.dll',
               'imageformats\qjpeg.dll', 'driver\LeicaUsb3Cam.inf') {
    if (-not (Test-Path (Join-Path $stage $f))) { throw "missing in package: $f" }
}

if (-not $Iscc) {
    foreach ($c in "$env:USERPROFILE\devtools\inno\IS6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
                   "$env:ProgramFiles\Inno Setup 6\ISCC.exe", "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe") {
        if (Test-Path $c) { $Iscc = $c; break }
    }
}
if (-not $Iscc) { throw 'Inno Setup 6 (ISCC.exe) not found - install it or pass -Iscc' }
$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null
& $Iscc "/DAppVersion=$version" "/DArch=$Arch" "/DStageDir=$stage" "/DRedistDir=$redistStage" "/DOutDir=$dist" (Join-Path $root 'installer\DMImaging.iss')
if ($LASTEXITCODE -ne 0) { throw 'Inno Setup failed' }
$setup = Join-Path $dist $(if ($Arch -eq 'x64') { "DMImaging-Setup-$version.exe" } else { "DMImaging-Setup-$version-$Arch.exe" })
Write-Host ("Installer: {0} ({1:N1} MB)" -f $setup, ((Get-Item $setup).Length / 1MB))
