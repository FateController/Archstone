$R='D:\Games\DS-Remake-Recomp'; $D="$R\Archstone-Essais\greffe2"; $Log="$D\pont.log"
if (Get-Process DSRemake,arch_emulator -ErrorAction SilentlyContinue | Where-Object { $_.Path -notlike "*precompile-as-emulator*" } | Where-Object { !$_.HasExited }) { "ABANDON jeu en cours" | Out-File -Encoding utf8 $Log; exit }
$env:PATH="$R\Archstone-Compilateurs\msys64\ucrt64\bin;"+$env:PATH
"DEBUT $(Get-Date -f HH:mm:ss) [greffe2] pont, aucune partie" | Out-File -Encoding utf8 $Log
& ninja.exe -C $D -k 0 -j 10 pont agc pont/sortie/prep/libSceAgcDriver.prx *>&1 | Out-File -Encoding utf8 "$D\pont-ninja.txt"
"PONT=$LASTEXITCODE $(Get-Date -f HH:mm:ss)" | Out-File -Append -Encoding utf8 $Log
"FIN" | Out-File -Append -Encoding utf8 $Log
