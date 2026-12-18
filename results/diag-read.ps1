$o = 'C:\Users\<user>\MCPU-work\v38\results'; $pcie = 'C:\Users\<user>\MCPU-work\v38\driver\out\mcpupcie.exe'
Start-Transcript -Path "$o\diag-read.log" -Force | Out-Null
& $pcie replay "$o\diag-counter-1to21.jsonl" "$o\diag-replies.jsonl" 2>&1 | Select-String 'MISMATCH|commands'
foreach ($i in 1..6) { "--- read $i"; & $pcie read 0x100 12 2>&1 }
"--- C11 header/status"; & $pcie read 0x0 12 2>&1
Stop-Transcript | Out-Null
