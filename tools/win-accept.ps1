# Native Windows 11 acceptance for a cross-built game binary (this host is WIN_RUNNER).
# Usage:  pwsh tools\win-accept.ps1 -Exe out\hello\x86_64-windows\hello.exe -Expected tests\elf\bin\hello.expected
# Prints "exit=<code>" and the fc.exe verdict; exits 0 only if the process exited 0 and the
# stdout bytes match the expected file exactly (the runtime opens stdout in binary mode, so
# no CRLF translation is involved).
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [Parameter(Mandatory = $true)][string]$Expected,
    [string[]]$GameArgs = @('--headless'),
    [string]$OutDir = 'runs\win'
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $OutDir | Out-Null
$name = [System.IO.Path]::GetFileNameWithoutExtension($Exe)
$out = Join-Path $OutDir "$name.out"
$err = Join-Path $OutDir "$name.err"
$p = Start-Process -FilePath (Resolve-Path $Exe) -ArgumentList $GameArgs -NoNewWindow -Wait -PassThru `
        -RedirectStandardOutput $out -RedirectStandardError $err
"exit=$($p.ExitCode)"
& fc.exe /b $out $Expected | Out-String | ForEach-Object { $_.Trim() }
$fcOk = ($LASTEXITCODE -eq 0)
if ($p.ExitCode -eq 0 -and $fcOk) { "WIN_ACCEPT_OK $name"; exit 0 }
"WIN_ACCEPT_FAIL $name (exit=$($p.ExitCode), fc=$LASTEXITCODE); stderr:"
Get-Content $err -ErrorAction SilentlyContinue | Select-Object -First 20
exit 1
