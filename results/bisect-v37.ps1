# Bisect: C11 regression on the v37 image (no DDR/SCN2). Read-only mailbox replays, run elevated.
$o = 'C:\Users\<user>\MCPU-work\v38\results'
$pcie = 'C:\Users\<user>\MCPU-work\v38\driver\out\mcpupcie.exe'
$camp = 'C:\Users\<user>\MCPU-driver\campaigns'
Start-Transcript -Path "$o\bisect-v37.log" -Force | Out-Null
"== device"; Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_10EE*' } | Select-Object Status, FriendlyName | Format-List | Out-String
"== info"; & $pcie info 2>&1 | Out-String
foreach ($run in 'counter-a', 'counter-b', 'primary', 'context') {
    $c = $run -replace '-[ab]$', ''
    "== $run"
    & $pcie replay "$camp\restored-c11-$c-raw.jsonl" "$o\bisect-v37-$run-replies.jsonl" 2>&1 | Select-Object -First 6 -Last 4 | Out-String
}
Stop-Transcript | Out-Null
