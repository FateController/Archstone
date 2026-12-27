# Reglages.ps1 - lit et ecrit les reglages d'image, les memes fichiers que le menu F1. Extrait du lanceur (archstone.ps1, methode quick).
# Charge une fois par Archstone.exe dans un PowerShell interne : Regler <json> rend du json.
param([string]$Racine)
$script:Racine=$Racine; $DryRun=$false; $script:GpuNom=''
. (Join-Path $Racine 'moteur\Sortie.ps1')
function Lire-Reglages {
 param($Params)
            $arch = Join-Path $script:Racine 'donnees\Archstone'
            $lev = Join-Path $arch 'leviers-astra'
            if (-not $script:GpuNom) {
                try {
                    $g = @(Get-CimInstance Win32_VideoController -ErrorAction Stop | ForEach-Object { [string]$_.Name })
                    $script:GpuNom = @(@($g | Where-Object { $_ -match 'RTX' }) + @($g | Where-Object { $_ -match 'NVIDIA|Radeon|Arc' }) + $g)[0]
                } catch { $script:GpuNom = '' }
            }
            $gpu = [string]$script:GpuNom
            $rtx = ($gpu -match 'RTX') -and (Test-Path -LiteralPath (Join-Path $script:Racine 'nvidia\nvngx_dlss.dll')) -and (Test-Path -LiteralPath (Join-Path $script:Racine 'nvidia\sl.interposer.dll'))   # DLSS seulement si ses fichiers sont la
            $lire = { param($f, $defaut) try { ([string](Get-Content -LiteralPath $f -TotalCount 1 -ErrorAction Stop)).Trim() } catch { $defaut } }
            
            # cle -> fichier, valeurs permises, defaut
            $fichiers = [ordered]@{
                up = @('reconstruction.txt', '^[0-2]$', '1'); dmode = @('sl-mode.txt', '^[0-6]$', '2'); fmode = @('fsr-mode.txt', '^[0-6]$', '2')
                model = @('dlss-preset.txt', '^[0-3]$', '0'); sharp = @('fsr-sharp.txt', '^(\d|[1-9]\d|100)$', '80'); out = @('sortie.txt', '^(auto|2160|1800|1440|1080|900|768|720|540|480)$', 'auto')
                fps = @('fps-limit.txt', '^(0|30|60|120|144|165|240)$', '0'); full = @('fullscreen.txt', '^[01]$', '1'); vsync = @('present-mode.txt', '^(immediate|mailbox|fifo)$', 'immediate')
                texl = @('ARCH_TEX_LOD.txt', '^[01368]$', '0'); texq = @('ARCH_TEX_QUALITY.txt', '^[0-3]$', '0'); aniso = @('ARCH_ANISO.txt', '^[0-4]$', '4'); preset = @('preset.txt', '^[0-4]$', '4'); skipintro = @('skip-intro.txt', '^[01]$', '0')
            }
            $options = @{ contact = 'r_contactShadowsEnabled'; ambient = 'r_enableAmbientShadowing'; blur = 'r_motionBlurEnable' }
            $optFile = Join-Path $lev 'options-jeu.txt'
            $lireOpt = {
                $h = @{}
                try { foreach ($l in @(Get-Content -LiteralPath $optFile -ErrorAction Stop)) { if ($l -match '^\s*(\w+)\s*=\s*(\S+)') { $h[$Matches[1]] = $Matches[2] } } } catch { }
                $h
            }
            $set = $null
            if ($Params -and $Params.PSObject.Properties['set']) { $set = $Params.set }
            if ($set) {
                if (@(Get-Process -Name 'DSRemake*' -ErrorAction SilentlyContinue).Count -gt 0) { return [pscustomobject]@{ ok = $false; error = 'Le jeu est ouvert : changez ce reglage dans le jeu, touche F1.' } }
                $v = @{}
                foreach ($p in $set.PSObject.Properties) {
                    $n = $p.Name; $x = [string]$p.Value
                    $motif = $(if ($fichiers.Contains($n)) { $fichiers[$n][1] } elseif ($options.ContainsKey($n)) { '^[01]$' } elseif ($n -eq 'res') { '^(100|95|90|85|80|77|75|70|67|65|60|59|58|55|50|45|40|35|33)$' } elseif ($n -eq 'relief') { '^[0-3]$' } elseif ($n -eq 'spot') { '^[0-2]$' } elseif ($n -eq 'fg') { '^[0-6]$' } elseif ($n -eq 'count') { '^[0-4]$' } elseif ($n -eq 'corner') { '^[0-3]$' } else { '^\b$' })
                    if ($x -notmatch $motif) { return [pscustomobject]@{ ok = $false; error = ($n + ' = ' + $x) } }
                    $v[$n] = $x
                }
                if (-not $DryRun) {
                    if (-not (Test-Path -LiteralPath $arch)) { [void](New-Item -ItemType Directory -Force -Path $arch) }
                    if (-not (Test-Path -LiteralPath $lev)) { [void](New-Item -ItemType Directory -Force -Path $lev) }
                    # memes valeurs que menuV2PresetApply dans F1 : relief, ombres des lumieres (toujours Complet=2, evite flashs noirs/fuites), contact, ambiant, textures VRAM
                    if ($v.ContainsKey('preset') -and $v['preset'] -ne '4') { $q = @(@('0', '2', '0', '0', '2'), @('1', '2', '0', '0', '1'), @('1', '2', '1', '1', '0'), @('2', '2', '1', '1', '0'))[[int]$v['preset']]; $v['relief'] = $q[0]; $v['spot'] = $q[1]; $v['contact'] = $q[2]; $v['ambient'] = $q[3]; if (-not $v.ContainsKey('texq')) {
                        if ($null -eq $script:limiteTextures) { $script:limiteTextures = & { . (Join-Path $script:Racine 'moteur\Detecter.ps1'); Get-ArchstoneLimiteDetectee } }
                        $v['texq'] = [string][Math]::Max([int]$q[4], [int]$script:limiteTextures) } }
                    elseif ($v.ContainsKey('relief') -or $v.ContainsKey('spot') -or $v.ContainsKey('contact') -or $v.ContainsKey('ambient')) { $v['preset'] = '4' }
                    foreach ($n in @($v.Keys)) { if ($fichiers.Contains($n)) { [System.IO.File]::WriteAllText((Join-Path $lev $fichiers[$n][0]), $v[$n], [System.Text.Encoding]::ASCII) } }
                    if ($v.ContainsKey('res')) {   # part de l'image finale ; 67 % = Qualite : une part qui est celle d'un mode choisit ce mode, les autres donnent Personnalise
                        $up = [string](& $lire (Join-Path $lev 'reconstruction.txt') '0'); $so = Get-ArchstoneSortie $lev
                        $m = $(if ($up -eq '1') { $script:PartsFsr } else { $script:PartsDlss }); $mode = 0
                        foreach ($k in $m.Keys) { if ($m[$k] -eq [int]$v['res'] -and -not ($up -eq '1' -and $k -eq 6)) { $mode = $k } }
                        [System.IO.File]::WriteAllText((Join-Path $lev $(if ($up -eq '1') { 'fsr-mode.txt' } else { 'sl-mode.txt' })), [string]$mode, [System.Text.Encoding]::ASCII)
                        [System.IO.File]::WriteAllText((Join-Path $lev 'render-height.txt'), [string](Get-ArchstoneHauteur $so ([int]$v['res'])), [System.Text.Encoding]::ASCII)
                        [System.IO.File]::WriteAllText((Join-Path $lev 'render-base.txt'), [string]$so, [System.Text.Encoding]::ASCII)
                    }
                    $ecrits = [ordered]@{}
                    foreach ($n in $options.Keys) { if ($v.ContainsKey($n)) { $ecrits[$options[$n]] = $(if ($v[$n] -eq '1') { 'true' } else { 'false' }) } }
                    if ($v.ContainsKey('spot')) {   # [ombres-moyen] 0 coupees, 1 Moyen, 2 Complet : memes fichiers que F1
                        $ecrits['r_enableSpotShadows'] = $(if ($v['spot'] -ne '0') { 'true' } else { 'false' })
                        if ($v['spot'] -ne '0') { [System.IO.File]::WriteAllText((Join-Path $lev 'ombres-lampes.txt'), $v['spot'], [System.Text.Encoding]::ASCII) }
                    }
                    if ($v.ContainsKey('relief')) {
                        $r = [int]$v['relief']
                        $ecrits['r_tessellationEnable'] = $(if ($r -gt 0) { 'true' } else { 'false' }); $ecrits['r_tessellationDensity'] = @('8.0', '8.0', '13.0', '18.0')[$r]
                        $ecrits['r_tessellationFadeOutStart'] = @('12.0', '12.0', '13', '15.0')[$r]; $ecrits['r_tessellationSmallestEdgeLength'] = @('0.04', '0.04', '0.04', '0.02')[$r]
                    }
                    if ($v.ContainsKey('preset') -and $v['preset'] -ne '4') { $ecrits['sunShadowMaxDistance'] = $(if ($v['preset'] -eq '0') { '80.0' } else { '200.0' }) }
                    if ($ecrits.Count -gt 0) {
                        $lignes = New-Object System.Collections.ArrayList
                        if (Test-Path -LiteralPath $optFile) { foreach ($l in @(Get-Content -LiteralPath $optFile)) { if (-not ($l -match '^\s*(\w+)\s*=' -and $ecrits.Contains($Matches[1]))) { [void]$lignes.Add($l) } } }
                        foreach ($n in $ecrits.Keys) { [void]$lignes.Add($n + '=' + $ecrits[$n]) }
                        Set-Content -LiteralPath $optFile -Value $lignes -Encoding ascii
                    }
                    if ($v.ContainsKey('fg') -or $v.ContainsKey('count') -or $v.ContainsKey('corner')) {
                        $o = @(((& $lire (Join-Path $arch 'overlay.txt') '1 0 1') + ' 0 1') -split '\s+')
                        if ($v.ContainsKey('count')) { $o[0] = $v['count'] }; if ($v.ContainsKey('fg')) { $o[1] = $v['fg'] }; if ($v.ContainsKey('corner')) { $o[2] = $v['corner'] }
                        [System.IO.File]::WriteAllText((Join-Path $arch 'overlay.txt'), ($o[0] + ' ' + $o[1] + ' ' + $o[2] + "`r`n"), [System.Text.Encoding]::ASCII)
                    }
                }
            }
            $o = @(((& $lire (Join-Path $arch 'overlay.txt') '1 0 1') + ' 0 1') -split '\s+')
            $rep = [ordered]@{ ok = $true; gpu = $gpu; nvidia = $rtx; dlssFg = $(if (-not $rtx) { 0 } elseif ($gpu -match 'RTX\s*50\d\d') { 6 } elseif ($gpu -match 'RTX\s*40\d\d') { 2 } else { 0 }); fg = $o[1]; count = $o[0]; corner = $o[2] }
            foreach ($n in $fichiers.Keys) { $x = ([string](& $lire (Join-Path $lev $fichiers[$n][0]) $fichiers[$n][2])).ToLowerInvariant(); if ($x -notmatch $fichiers[$n][1]) { $x = $fichiers[$n][2] }; $rep[$n] = $x }
            $rep['res'] = [string](Get-ArchstonePart $lev); $rep['sortie'] = [string](Get-ArchstoneSortie $lev)
            $rep['introvue'] = $(if (Test-Path -LiteralPath (Join-Path $arch 'intro-vue.txt')) { '1' } else { '0' })
            $h = & $lireOpt
            foreach ($n in $options.Keys) { $x = $h[$options[$n]]; $rep[$n] = $(if ($null -eq $x) { $(if ($n -eq 'blur') { '0' } else { '1' }) } elseif ($x -match '^(true|1)') { '1' } else { '0' }) }
            $rep['spot'] = $(if ([string]$h['r_enableSpotShadows'] -match '^(false|0)') { '0' } elseif ((& $lire (Join-Path $lev 'ombres-lampes.txt') '2') -eq '1') { '1' } else { '2' })
            $d = 0.0; [void][double]::TryParse([string]$h['r_tessellationDensity'], [System.Globalization.NumberStyles]::Float, [System.Globalization.CultureInfo]::InvariantCulture, [ref]$d)
            $rep['relief'] = $(if ([string]$h['r_tessellationEnable'] -match '^(false|0)') { '0' } elseif ($d -ge 17) { '3' } elseif ($d -ge 12) { '2' } else { '1' })
            if ($rep['preset'] -eq '4') { $k = @('0200', '1200', '1211', '2211').IndexOf($rep['relief'] + $rep['spot'] + $rep['contact'] + $rep['ambient']); if ($k -ge 0) { $rep['preset'] = [string]$k } }   # memes valeurs = meme nom
            return [pscustomobject]$rep
        
}
function Regler { param([string]$Json) $p=$null; if($Json){ $p=$Json | ConvertFrom-Json }; Lire-Reglages $p | ConvertTo-Json -Compress -Depth 4 }
