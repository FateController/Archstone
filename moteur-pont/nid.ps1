$R='D:\Games\DS-Remake-Recomp'; $D="$R\Archstone-Essais\greffe2"; $B="$R\Developpement\Build-Archstone-Neuf\core\libs"; $env:PATH="$R\Archstone-Compilateurs\msys64\ucrt64\bin;"+$env:PATH
New-Item -ItemType Directory -Force "$D\pret" | Out-Null
& objcopy.exe --strip-debug "$D\pont\sortie\libSceAgcDriver.prx" "$D\pret\libSceAgcDriver.prx" *>&1 | Out-File -Encoding utf8 "$D\nid.txt"
Push-Location $B; & "$B\nid_patcher.exe" libSceAgcDriver --preserve-export-list "$B\libc.exports" "$D\pret\libSceAgcDriver.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"; "NID=$LASTEXITCODE" | Out-File -Append -Encoding utf8 "$D\nid.txt"; Pop-Location
& objdump.exe -p "$D\pret\libSceAgcDriver.prx" | Select-String 'DLL Name|tlsoffset' | Out-File -Append -Encoding utf8 "$D\nid.txt"
& objdump.exe -p "$D\pret\libSceAgcDriver.prx" | Select-String 'AgcDriver.*nid_|ComputeContain|SDL_ShowMessageBox' | Out-File -Encoding utf8 "$D\exports-neuf.txt"
& objcopy.exe --rename-section .eh_frame=.ehfram --rename-section .eh_fram=.ehfram "$D\agc\sortie\libSceAgc.prx" "$D\pret\libSceAgc.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"
Push-Location $B; & "$B\nid_patcher.exe" libSceAgc --preserve-export-list "$B\libc.exports" "$D\pret\libSceAgc.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"; "NID2=$LASTEXITCODE" | Out-File -Append -Encoding utf8 "$D\nid.txt"; Pop-Location
& objcopy.exe --rename-section .eh_frame=.ehfram --rename-section .eh_fram=.ehfram "$D\psml\sortie\libScePsml.prx" "$D\pret\libScePsml.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"
Push-Location $B; & "$B\nid_patcher.exe" libScePsml --preserve-export-list "$B\libc.exports" "$D\pret\libScePsml.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"; "NID3=$LASTEXITCODE" | Out-File -Append -Encoding utf8 "$D\nid.txt"; Pop-Location
# le jeu charge libScePsml_debug.prx (partie9 : seule l'autre copie avait ete remplacee) : meme module sous les deux noms
& objcopy.exe --rename-section .eh_frame=.ehfram --rename-section .eh_fram=.ehfram "$D\psml\sortie\libScePsml.prx" "$D\pret\libScePsml_debug.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"
Push-Location $B; & "$B\nid_patcher.exe" libScePsml_debug --preserve-export-list "$B\libc.exports" "$D\pret\libScePsml_debug.prx" *>&1 | Out-File -Append -Encoding utf8 "$D\nid.txt"; "NID4=$LASTEXITCODE" | Out-File -Append -Encoding utf8 "$D\nid.txt"; Pop-Location
'FIN' | Out-File -Append -Encoding utf8 "$D\nid.txt"
