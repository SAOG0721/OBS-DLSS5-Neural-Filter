# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][string]$PackageRoot)
$ErrorActionPreference='Stop'
$project=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$fixture=Join-Path $project ('tests\results\delivery-verified-'+[Guid]::NewGuid().ToString('N'))
$target=Join-Path $fixture 'OBS Application'
$backup=Join-Path $fixture 'backups'
$exe=Join-Path $target 'bin\64bit\obs64.exe'
$oldPlugin=Join-Path $target 'obs-plugins\64bit\obs-dlss5.dll'
foreach ($file in @($exe,$oldPlugin)) {
    New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($file)) -Force | Out-Null
    [IO.File]::WriteAllBytes($file,[Text.Encoding]::UTF8.GetBytes('existing application fixture'))
}
$originalHash=(Get-FileHash -LiteralPath $oldPlugin -Algorithm SHA256).Hash
$sentinel=Join-Path $target 'user-note.txt'
[IO.File]::WriteAllText($sentinel,'preserve destination-only files')
$preview=& (Join-Path $project 'scripts\Deploy-SteamLocal.ps1') -ObsRoot $target -PackageRoot $PackageRoot -BackupRoot $backup
if ((Get-FileHash -LiteralPath $oldPlugin -Algorithm SHA256).Hash -ne $originalHash -or (Test-Path -LiteralPath $backup)) {
    throw 'Preview wrote to installed files or created a backup'
}
$result=& (Join-Path $project 'scripts\Deploy-SteamLocal.ps1') -ObsRoot $target -PackageRoot $PackageRoot -BackupRoot $backup -Apply
if ($result.State -ne 'Installed') { throw 'Deployment did not finish' }
$receipt=Get-Content -LiteralPath $result.Receipt -Raw -Encoding UTF8 | ConvertFrom-Json
if ($receipt.State -ne 'Installed' -or !$receipt.Entries.Count) { throw 'Backup receipt is incomplete' }
foreach ($entry in $receipt.Entries) {
    $file=Join-Path $target $entry.Relative
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $entry.InstalledSHA256) { throw 'Installed checksum differs from receipt' }
}
$restored=& (Join-Path $receipt.BackupDirectory 'Restore.ps1') -Receipt $result.Receipt -Apply
if ($restored.State -ne 'Restored' -or (Get-FileHash -LiteralPath $oldPlugin -Algorithm SHA256).Hash -ne $originalHash) {
    throw 'Rollback did not restore the prior plugin'
}
if (!(Test-Path -LiteralPath $sentinel) -or (Get-ChildItem -LiteralPath $target -Recurse -File).Count -ne 3) {
    throw 'Rollback removed destination-only files or left added package files'
}
if (Test-Path -LiteralPath (Join-Path $target 'obs-plugins\64bit\runtime\dlssnr-amd')) {
    throw 'Rollback left AMD preview runtime directory behind'
}
[pscustomobject]@{State='Passed'; PowerShell=$PSVersionTable.PSVersion.ToString(); Fixture=$fixture; Receipt=$result.Receipt}
