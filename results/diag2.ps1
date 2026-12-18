# v38 C11 diagnosis: is the ops-10/11 counter mismatch deterministic? how widespread? Read-only replays, run elevated.
$o = 'C:\Users\<user>\MCPU-work\v38\results'
$pcie = 'C:\Users\<user>\MCPU-work\v38\driver\out\mcpupcie.exe'
$camp = 'C:\Users\<user>\MCPU-driver\campaigns'
Start-Transcript -Path "$o\diag2.log" -Force | Out-Null
foreach ($run in 'counter-a', 'counter-b', 'primary', 'context') {
    $c = $run -replace '-[ab]$', ''
    "== $run"
    & $pcie replay "$camp\restored-c11-$c-raw.jsonl" "$o\diag2-$run-replies.jsonl" 2>&1 | Select-Object -First 6 -Last 4 | Out-String
}
Stop-Transcript | Out-Null
