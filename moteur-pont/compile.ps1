$R='D:\Games\DS-Remake-Recomp'; $D="$R\Archstone-Essais\greffe2"; $Log="$D\compile.log"; $B="$D\build"
if (Get-Process DSRemake,arch_emulator -ErrorAction SilentlyContinue | Where-Object { $_.Path -notlike "*precompile-as-emulator*" } | Where-Object { !$_.HasExited }) { "ABANDON jeu en cours $(Get-Date -f HH:mm:ss)" | Out-File -Encoding utf8 $Log; exit }
$C="$R\Archstone-Compilateurs\msys64"; $env:PATH="$C\ucrt64\bin;$C\clang64\bin;"+$env:PATH; $M=$C -replace '\\','/'
"DEBUT $(Get-Date -f HH:mm:ss) [greffe2] moteur seul, aucune partie" | Out-File -Encoding utf8 $Log
if(!(Test-Path "$B\build.ninja") -or (Get-Item "$D\moteur\CMakeLists.txt").LastWriteTime -gt (Get-Item "$B\build.ninja").LastWriteTime){
& cmake.exe -DCMAKE_BUILD_TYPE=Release "-DCMAKE_C_COMPILER=$M/clang64/bin/clang.exe" "-DCMAKE_CXX_COMPILER=$M/clang64/bin/clang++.exe" -DARCHPC_SOURCE_DIR=D:/Games/DS-Remake-Recomp/Archstone-Sources -DCMAKE_C_COMPILER_TARGET=x86_64-w64-windows-gnu -DCMAKE_CXX_COMPILER_TARGET=x86_64-w64-windows-gnu "-DCMAKE_SYSROOT=$M/ucrt64" -DCMAKE_CXX_FLAGS=-stdlib=libstdc++ -DCMAKE_C_FLAGS=-stdlib=libstdc++ -GNinja -S "$D\moteur" -B $B *>&1 | Out-File -Encoding utf8 "$D\configure.txt"
"CONFIGURE=$LASTEXITCODE $(Get-Date -f HH:mm:ss)" | Out-File -Append -Encoding utf8 $Log
if($LASTEXITCODE -ne 0){ "FIN" | Out-File -Append -Encoding utf8 $Log; exit } }
& ninja.exe -C $B -k 0 -j 10 moteur *>&1 | Out-File -Encoding utf8 "$D\ninja.txt"
"BUILD=$LASTEXITCODE $(Get-Date -f HH:mm:ss)" | Out-File -Append -Encoding utf8 $Log
"FIN" | Out-File -Append -Encoding utf8 $Log
