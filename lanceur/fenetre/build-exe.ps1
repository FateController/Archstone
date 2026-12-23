# Compile Archstone.exe avec le compilateur C# livre avec .NET Framework 4 (aucune installation).
#   powershell -NoProfile -ExecutionPolicy Bypass -File build-exe.ps1 [-Out <fichier>]
# Sans -Out : ecrit Archstone.nouveau.exe a cote de ce script. Il ne remplace jamais l'exe en
# service lui-meme : on verifie d'abord (--selfcheck), puis on copie.
param([string]$Out = '')
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Out) { $Out = Join-Path $here 'Archstone.nouveau.exe' }
$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path -LiteralPath $csc)) { $csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework\v4.0.30319\csc.exe' }
if (-not (Test-Path -LiteralPath $csc)) { 'ERREUR : csc.exe introuvable (.NET Framework 4)'; exit 1 }
$ico = Join-Path (Split-Path -Parent $here) 'archstone.ico'
$a = @('/nologo', '/codepage:65001', '/target:winexe', '/platform:anycpu', '/optimize+', '/warn:4',
       '/r:System.dll', '/r:System.Windows.Forms.dll', '/r:System.Drawing.dll', ('/out:' + $Out))
if (Test-Path -LiteralPath $ico) { $a += ('/win32icon:' + $ico) }
& $csc @a (Join-Path $here 'Archstone.cs') (Join-Path $here 'Ouverture.cs')
if ($LASTEXITCODE -ne 0) { 'ERREUR : compilation, code ' + $LASTEXITCODE; exit $LASTEXITCODE }
'ecrit : ' + $Out + '  ' + (Get-Item -LiteralPath $Out).Length + ' o  ' + (Get-FileHash -LiteralPath $Out -Algorithm SHA256).Hash
exit 0
