<#
.SYNOPSIS
  Fills the winget manifests for a release from a built Hush.exe: version, download URL and SHA-256.

.DESCRIPTION
  Copies the newest folder under winget/manifests/s/shanuflash/Hush to one named for the version
  (or reuses it when it is the same version), then rewrites PackageVersion, InstallerUrl,
  InstallerSha256 and ReleaseNotesUrl in it. Hash the exe that is attached to the GitHub release,
  not a local rebuild: the build is not byte-for-byte reproducible.

  The version defaults to version.h. Nothing is submitted anywhere.

.EXAMPLE
  .\winget\update-manifest.ps1 -ExePath C:\Downloads\Hush.exe

  Then submit, either way:
    wingetcreate submit winget\manifests\s\shanuflash\Hush\<version>        (needs a GitHub token)
    or fork microsoft/winget-pkgs, copy the folder to manifests/s/shanuflash/Hush/<version>/ and open a PR.
  First submission only: run `winget validate --manifest <folder>` and `winget install --manifest <folder>` first.
#>
param(
    [Parameter(Mandatory)][string]$ExePath,
    [string]$Version
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not (Test-Path $ExePath)) { throw "No such file: $ExePath" }

if (-not $Version) {
    $h = Get-Content (Join-Path $root 'version.h') -Raw
    $parts = foreach ($p in 'MAJOR', 'MINOR', 'PATCH') {
        if ($h -notmatch "(?m)^#define HUSH_VERSION_$p (\d+)\s*$") { throw "HUSH_VERSION_$p not found in version.h" }
        $Matches[1]
    }
    $Version = $parts -join '.'
}
$exeVer = (Get-Item $ExePath).VersionInfo.ProductVersion
if ($exeVer -ne $Version) { Write-Warning "The exe says version $exeVer but the manifest is for $Version." }

$base = Join-Path $root 'winget\manifests\s\shanuflash\Hush'
$dest = Join-Path $base $Version
if (-not (Test-Path $dest)) {
    $src = Get-ChildItem $base -Directory | Sort-Object { [version]$_.Name } | Select-Object -Last 1
    if (-not $src) { throw "No manifest folder under $base to copy from" }
    Copy-Item $src.FullName $dest -Recurse
}

$sha = (Get-FileHash $ExePath -Algorithm SHA256).Hash.ToUpper()
$url = "https://github.com/shanuflash/hush/releases/download/v$Version/Hush.exe"
$notes = "https://github.com/shanuflash/hush/releases/tag/v$Version"
foreach ($f in Get-ChildItem $dest -Filter *.yaml) {
    $t = Get-Content $f.FullName -Raw
    $t = $t -replace '(?m)^PackageVersion: .*$', "PackageVersion: $Version"
    $t = $t -replace '(?m)^(\s*)InstallerUrl: .*$', "`$1InstallerUrl: $url"
    $t = $t -replace '(?m)^(\s*)InstallerSha256: .*$', "`$1InstallerSha256: $sha"
    $t = $t -replace '(?m)^ReleaseNotesUrl: .*$', "ReleaseNotesUrl: $notes"
    [IO.File]::WriteAllText($f.FullName, $t, (New-Object Text.UTF8Encoding $false))
}
Write-Host "Updated $dest"
Write-Host "  version $Version"
Write-Host "  url     $url"
Write-Host "  sha256  $sha"
