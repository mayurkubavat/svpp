<#
.SYNOPSIS
  Stages and packs SV++ into a Microsoft Store MSIX package and verifies payload integrity.

.EXAMPLE
  pwsh -File scripts/package_windows_msix.ps1 `
    -Version 1.10.0 `
    -Arch x64 `
    -IdentityName "MayurKubavat.SVpp" `
    -Publisher "CN=00000000-0000-0000-0000-000000000000"
#>
[CmdletBinding()]
param(
  [string]$Version = "1.15.0",
  [ValidateSet("x64", "arm64")]
  [string]$Arch = "x64",
  [string]$BuildDir = "out/build/windows-release",
  [string]$DistDir = "apps/svpp-studio/dist",
  [string]$OutDir = "out/dist/windows",
  [string]$IdentityName = "MayurKubavat.SVpp",
  [string]$Publisher = "CN=00000000-0000-0000-0000-000000000000",
  [string]$PublisherDisplayName = "Mayur Kubavat",
  [switch]$SelfSign
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Resolve-RepoPath([string]$RelOrAbs) {
  if ([System.IO.Path]::IsPathRooted($RelOrAbs)) {
    return $RelOrAbs
  }
  return Join-Path $RepoRoot $RelOrAbs
}

function Normalize-MsixVersion([string]$Raw) {
  $clean = $Raw.TrimStart('v', 'V')
  $parts = $clean.Split('.')
  while ($parts.Count -lt 4) {
    $parts += "0"
  }
  return ($parts[0..3] -join '.')
}

function Find-WindowsSdkTool([string]$ToolName) {
  $cmd = Get-Command $ToolName -ErrorAction SilentlyContinue
  if ($cmd) {
    return $cmd.Source
  }
  $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
  if (Test-Path $kitsRoot) {
    $candidates = Get-ChildItem -Path $kitsRoot -Directory |
      Where-Object { $_.Name -match '^10\.' } |
      Sort-Object Name -Descending
    foreach ($dir in $candidates) {
      foreach ($sub in @("x64", "arm64", "x86")) {
        $p = Join-Path $dir.FullName "$sub\$ToolName"
        if (Test-Path $p) {
          return $p
        }
      }
    }
  }
  throw "Could not locate Windows SDK tool '$ToolName'. Install Windows 10/11 SDK."
}

$BuildRoot = Resolve-RepoPath $BuildDir
$DistRoot = Resolve-RepoPath $DistDir
$OutRoot = Resolve-RepoPath $OutDir
$MsixVersion = Normalize-MsixVersion $Version

$StudioExe = Join-Path $BuildRoot "apps/svpp-studio/host/svpp-studio.exe"
$CliExe = Join-Path $BuildRoot "apps/svpp/svpp.exe"
$UvmDir = Join-Path $RepoRoot "share/uvm"
$ManifestTemplate = Join-Path $RepoRoot "packaging/windows/AppxManifest.xml.in"
$AssetsSrc = Join-Path $RepoRoot "packaging/windows/assets"

foreach ($req in @($StudioExe, $CliExe, (Join-Path $DistRoot "index.html"), (Join-Path $UvmDir "uvm_pkg.sv"), $ManifestTemplate)) {
  if (-not (Test-Path $req)) {
    throw "Required input missing: $req"
  }
}

$StageDir = Join-Path $OutRoot "stage-$Arch"
if (Test-Path $StageDir) {
  Remove-Item -Recurse -Force $StageDir
}
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "Assets") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "dist") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "share/uvm") | Out-Null

Copy-Item -Force $StudioExe (Join-Path $StageDir "svpp-studio.exe")
Copy-Item -Force $CliExe (Join-Path $StageDir "svpp.exe")
foreach ($dllDir in @((Split-Path -Parent $CliExe), (Split-Path -Parent $StudioExe))) {
  Get-ChildItem -Path $dllDir -Filter "*.dll" -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -Force $_.FullName (Join-Path $StageDir $_.Name)
  }
}
Copy-Item -Recurse -Force (Join-Path $DistRoot "*") (Join-Path $StageDir "dist")
Copy-Item -Recurse -Force (Join-Path $UvmDir "*") (Join-Path $StageDir "share/uvm")
foreach ($extraShare in @("uvm2020", "uvm-ms", "vams")) {
  $extraSrc = Join-Path $RepoRoot "share/$extraShare"
  if (Test-Path $extraSrc) {
    $extraDst = Join-Path $StageDir "share/$extraShare"
    New-Item -ItemType Directory -Force -Path $extraDst | Out-Null
    Copy-Item -Recurse -Force (Join-Path $extraSrc "*") $extraDst
  }
}
Copy-Item -Force (Join-Path $AssetsSrc "*.png") (Join-Path $StageDir "Assets")

$manifestContent = Get-Content -Raw -Encoding UTF8 $ManifestTemplate
$manifestContent = $manifestContent.Replace("@SVPP_MSIX_IDENTITY_NAME@", $IdentityName)
$manifestContent = $manifestContent.Replace("@SVPP_MSIX_PUBLISHER@", $Publisher)
$manifestContent = $manifestContent.Replace("@SVPP_MSIX_VERSION@", $MsixVersion)
$manifestContent = $manifestContent.Replace("@SVPP_MSIX_ARCH@", $Arch)
$manifestContent = $manifestContent.Replace("@SVPP_MSIX_PUBLISHER_DISPLAY_NAME@", $PublisherDisplayName)

$ManifestOut = Join-Path $StageDir "AppxManifest.xml"
[System.IO.File]::WriteAllText($ManifestOut, $manifestContent, [System.Text.UTF8Encoding]::new($false))

# Structural verification before MakeAppx
$RequiredStaged = @(
  "AppxManifest.xml",
  "svpp-studio.exe",
  "svpp.exe",
  "dist/index.html",
  "share/uvm/uvm_pkg.sv",
  "Assets/StoreLogo.png",
  "Assets/Square44x44Logo.png",
  "Assets/Square150x150Logo.png",
  "Assets/Wide310x150Logo.png"
)
foreach ($rel in $RequiredStaged) {
  $p = Join-Path $StageDir $rel
  if (-not (Test-Path $p)) {
    throw "MSIX stage verification failed: missing $rel"
  }
}

# Validate XML well-formedness & zero leftover template tokens
[xml]$parsedManifest = Get-Content -Raw -Encoding UTF8 $ManifestOut
if ($manifestContent -match '@SVPP_MSIX_') {
  throw "MSIX manifest still contains unreplaced @SVPP_MSIX_* placeholders!"
}
if ($parsedManifest.Package.Properties.DisplayName -ne "SV++") {
  throw "Unexpected DisplayName in AppxManifest.xml (expected 'SV++')."
}

$MakeAppx = Find-WindowsSdkTool "MakeAppx.exe"
$MsixPath = Join-Path $OutRoot "SVpp-$MsixVersion-$Arch.msix"
if (Test-Path $MsixPath) {
  Remove-Item -Force $MsixPath
}

Write-Host "==> Packing MSIX via $MakeAppx -> $MsixPath"
& $MakeAppx pack /d $StageDir /p $MsixPath /o
if ($LASTEXITCODE -ne 0) {
  throw "MakeAppx.exe pack failed with exit code $LASTEXITCODE"
}

if ($SelfSign) {
  $SignTool = Find-WindowsSdkTool "signtool.exe"
  $cert = New-SelfSignedCertificate -Type Custom -Subject $Publisher `
    -KeyUsage DigitalSignature -FriendlyName "SV++ Local Sideload Dev Cert" `
    -CertStoreLocation "Cert:\CurrentUser\My" `
    -TextExtension @("2.5.29.37={text}1.3.6.1.5.5.7.3.3", "2.5.29.19={text}")
  $pfxPath = Join-Path $OutRoot "svpp-dev-sideload.pfx"
  $pw = ConvertTo-SecureString -String "svpp-dev-local" -Force -AsPlainText
  Export-PfxCertificate -Cert $cert -FilePath $pfxPath -Password $pw | Out-Null
  Write-Host "==> Self-signing MSIX for local sideload testing -> $MsixPath"
  & $SignTool sign /fd SHA256 /a /f $pfxPath /p "svpp-dev-local" $MsixPath
  if ($LASTEXITCODE -ne 0) {
    throw "signtool.exe failed with exit code $LASTEXITCODE"
  }
}

$info = Get-Item $MsixPath
Write-Host ("SV++ MSIX ready: {0} ({1:N0} bytes)" -f $info.FullName, $info.Length)
