# SPDX-License-Identifier: Apache-2.0
# Downloads and verifies the signed Windows USB driver and libusbK runtime.
[CmdletBinding()]
param(
    [Parameter(Mandatory=$true)][string]$DriverDirectory,
    [Parameter(Mandatory=$true)][string]$QemuBin
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

function Assert-Hash([string]$Path, [string]$Expected, [string]$Label) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "$Label not found: $Path" }
    $actual = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToUpperInvariant()
    if ($actual -ne $Expected.ToUpperInvariant()) { throw "$Label SHA-256 mismatch: $actual" }
}

$work = Join-Path $env:TEMP ("wsm-iphone-usb-" + [guid]::NewGuid().ToString('N'))
$driverExtract = Join-Path $work 'driver'
$apiExtract = Join-Path $work 'api'
New-Item -ItemType Directory -Force -Path $work,$driverExtract,$apiExtract,$DriverDirectory,$QemuBin | Out-Null

try {
    $driverArchive = Join-Path $work 'libusb-win32-bin-1.4.0.2.zip'
    $driverUrl = 'https://github.com/mcuee/libusb-win32/releases/download/release_1.4.0.2/libusb-win32-bin-1.4.0.2.zip'
    Invoke-WebRequest -Uri $driverUrl -OutFile $driverArchive
    Assert-Hash $driverArchive '00004C92CDB99BE36E17FB2377165EB97E63B48BA895BFC04A642EA9C3E26D94' 'libusb-win32 archive'
    Expand-Archive -LiteralPath $driverArchive -DestinationPath $driverExtract -Force

    $driverRoot = Join-Path $driverExtract 'libusb-win32-bin-1.4.0.2'
    $driverSource = Join-Path $driverRoot 'bin/amd64/libusb0.sys'
    Assert-Hash $driverSource 'CDA0070FE4F7C5DE5D3BB06FA6D7E29E6F6740C0F2FA319FB5C1AF235D78D616' 'libusb0.sys'
    $signature = Get-AuthenticodeSignature -LiteralPath $driverSource
    if ($signature.Status -ne 'Valid') { throw "libusb0.sys Authenticode signature is not valid: $($signature.Status)" }

    foreach ($license in @(
        @{ Name='COPYING_GPL.txt'; Hash='8CEB4B9EE5ADEDDE47B31E975C1D90C73AD27B6B165A1DCD80C7C545EB65B903' },
        @{ Name='COPYING_LGPL.txt'; Hash='DA7EABBB7AFDF7D3AE5E9F223AA5BDC1EECE45AC569DC21B3B037520B4464768' }
    )) {
        $licenseSource = Join-Path $driverRoot $license.Name
        Assert-Hash $licenseSource $license.Hash $license.Name
    }

    $apiArchive = Join-Path $work 'libusbK-3.1.0.0-bin.7z'
    $apiUrl = 'https://github.com/mcuee/libusbk/releases/download/V3.1.0.0/libusbK-3.1.0.0-bin.7z'
    Invoke-WebRequest -Uri $apiUrl -OutFile $apiArchive
    Assert-Hash $apiArchive '38605D8D5A86F408A4B7BEC60F6D4A096050EEE72F89A63A8D5BE125252D3FE7' 'libusbK archive'

    $sevenZip = (Get-Command 7z.exe -ErrorAction SilentlyContinue).Source
    if (-not $sevenZip) {
        $candidate = Join-Path $env:ProgramFiles '7-Zip/7z.exe'
        if (Test-Path -LiteralPath $candidate) { $sevenZip = $candidate }
    }
    if (-not $sevenZip) {
        $x86 = [Environment]::GetFolderPath([Environment+SpecialFolder]::ProgramFilesX86)
        $candidate = Join-Path $x86 '7-Zip/7z.exe'
        if (Test-Path -LiteralPath $candidate) { $sevenZip = $candidate }
    }
    if (-not $sevenZip) { throw '7-Zip command-line extractor is required to unpack the pinned libusbK release.' }
    & $sevenZip x $apiArchive "-o$apiExtract" -y | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "7-Zip could not extract libusbK archive: $LASTEXITCODE" }

    $apiSource = Join-Path $apiExtract 'libusbK-3.1.0.0-bin/bin/dll/amd64/libusbK.dll'
    Assert-Hash $apiSource '0690CD87D0069EDAC3A867E0B51F379AFA77159EDA3B45CD02740FC6AFB546D8' 'libusbK.dll'

    $bsdLicense = Join-Path $work 'LICENSE-libusbK-BSD.txt'
    Invoke-WebRequest -Uri 'https://raw.githubusercontent.com/mcuee/libusbk/bbd3aaa7650fd479ac888f33d76a46fd6aac7652/libusbK/license/LICENSE-bsd.txt' -OutFile $bsdLicense
    Assert-Hash $bsdLicense '0649D566561CE1A8B0F7521C4C62E046F7EF81CEFE0A993C9463A3E3F4A8A328' 'libusbK BSD license'

    Copy-Item -LiteralPath $driverSource -Destination (Join-Path $DriverDirectory 'libusb0.sys') -Force
    Copy-Item -LiteralPath $apiSource -Destination (Join-Path $QemuBin 'libusbK.dll') -Force
    $licenses = Join-Path (Split-Path -Parent $DriverDirectory) 'licenses'
    New-Item -ItemType Directory -Force -Path $licenses | Out-Null
    Copy-Item -LiteralPath (Join-Path $driverRoot 'COPYING_GPL.txt') -Destination $licenses -Force
    Copy-Item -LiteralPath (Join-Path $driverRoot 'COPYING_LGPL.txt') -Destination $licenses -Force
    Copy-Item -LiteralPath $bsdLicense -Destination $licenses -Force

    $manifest = [ordered]@{
        schema = 1
        driver = @{ version='libusb-win32 1.4.0.2'; file='libusb0.sys'; sha256='CDA0070FE4F7C5DE5D3BB06FA6D7E29E6F6740C0F2FA319FB5C1AF235D78D616'; authenticode=$signature.Status.ToString() }
        api = @{ version='libusbK 3.1.0.0'; file='libusbK.dll'; sha256='0690CD87D0069EDAC3A867E0B51F379AFA77159EDA3B45CD02740FC6AFB546D8' }
        source = 'https://github.com/mcuee/libusb-win32/releases/tag/release_1.4.0.2'
        api_source = 'https://github.com/mcuee/libusbk/releases/tag/V3.1.0.0'
    }
    $manifest | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path (Split-Path -Parent $DriverDirectory) 'driver-manifest.json') -Encoding utf8
    Write-Output 'Verified and staged libusb0.sys and libusbK.dll.'
}
finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
