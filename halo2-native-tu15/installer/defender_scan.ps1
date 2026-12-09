# defender_scan.ps1 - pre-release antivirus check: unpack a release zip (or take a folder) and scan every exe/dll
# with Microsoft Defender WITHOUT quarantining anything (-DisableRemediation), then print one verdict per file.
#
#   powershell -ExecutionPolicy Bypass -File defender_scan.ps1 -Zip Halo2-Recomp-vX.Y.Z-Windows-x64.zip
#
# Run it on a PC with cloud protection on (origin flagged 1.1.1 as Trojan:Win32/Wacatac.B!ml on 2026-11-28
# while this dev PC passed it), before publishing. Exit code 0 = all clean, 1 = something was flagged.
param([string]$Zip = '', [string]$Dir = '')
$mp = "$env:ProgramFiles\Windows Defender\MpCmdRun.exe"
if ($Zip) {
    $Dir = Join-Path $env:TEMP ("h2scan_" + [guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory $Dir | Out-Null
    tar.exe -xf $Zip -C $Dir
}
if (-not $Dir -or -not (Test-Path $Dir)) { 'usage: -Zip <release zip> or -Dir <folder>'; exit 2 }
& $mp -SignatureUpdate | Out-Null
"Defender definitions " + (Get-MpComputerStatus).AntivirusSignatureVersion + ", cloud protection " + (Get-MpPreference).MAPSReporting
$bad = 0
Get-ChildItem $Dir -Recurse -File -Include *.exe, *.dll | ForEach-Object {
    $out = & $mp -Scan -ScanType 3 -File $_.FullName -DisableRemediation
    if ($LASTEXITCODE -eq 0) { "clean    $($_.Name)" }
    else { $bad++; "FLAGGED  $($_.Name)  " + (($out | Select-String 'Threat') -join ' ') }
}
if ($Zip) { Remove-Item $Dir -Recurse -Force -ErrorAction SilentlyContinue }
if ($bad) { "$bad file(s) flagged: do not publish; submit them at https://www.microsoft.com/wdsi/filesubmission (Software developer)"; exit 1 }
'all clean'; exit 0
