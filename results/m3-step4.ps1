# M3 step 4 (2-4): info, C11 regression, first DMA (smoke). Run elevated. Stops at the first failure.
$ErrorActionPreference = 'Continue'
$o = 'C:\Users\<user>\MCPU-work\v38\results'
$scn2 = 'C:\Users\<user>\MCPU-work\v38\host-scn2\target\release\scn2-host.exe'
$pcie = 'C:\Users\<user>\MCPU-work\v38\driver\out\mcpupcie.exe'
$camp = 'C:\Users\<user>\MCPU-driver\campaigns'
$t0 = Get-Date
Start-Transcript -Path "$o\m3-step4.log" -Force | Out-Null
function Show-Events {
    "== System log since start (errors/warnings, or DMA/IOMMU/PCI/WHEA related)"
    Get-WinEvent -FilterHashtable @{LogName = 'System'; StartTime = $t0.AddMinutes(-1) } -ErrorAction SilentlyContinue |
        Where-Object { $_.Level -le 3 -or $_.ProviderName -match 'DMA|Iommu|WHEA|pci|Kernel-PnP|mcpubar' } |
        Select-Object TimeCreated, Id, LevelDisplayName, ProviderName, @{n = 'Msg'; e = { ($_.Message -split "`n")[0] } } |
        Format-Table -AutoSize -Wrap | Out-String -Width 200
}
try {
    "== 2. scn2-host info"
    & $scn2 info; if ($LASTEXITCODE) { throw "info failed ($LASTEXITCODE)" }
    "== 3. C11 regression (recorded UART campaigns replayed over PCIe)"
    foreach ($c in 'counter', 'primary', 'context') {
        $out = & $pcie replay "$camp\restored-c11-$c-raw.jsonl" "$o\m3-c11-$c-replies.jsonl" 2>&1 | Out-String
        $out.Trim()
        if ($LASTEXITCODE -or $out -notmatch 'mismatched 0\b') { throw "C11 $c replay not byte-identical (exit $LASTEXITCODE)" }
    }
    "== 4. scn2-host smoke (first DMA)"
    & $scn2 smoke; if ($LASTEXITCODE) { throw "smoke failed ($LASTEXITCODE)" }
    "== after smoke"
    & $scn2 info
    "STEP4_OK"
} catch {
    "STOPPED: $_"
} finally {
    Show-Events
    Stop-Transcript | Out-Null
}
