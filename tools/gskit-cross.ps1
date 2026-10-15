# gsKit cross-host check (M3.6c, docs/gskit-status.md "Cross-host"): Windows-native run of each
# example's cross-built .exe against the Linux run of the same build. This host is WIN_RUNNER.
#
#   pwsh tools\gskit-cross.ps1 [-Mode interp|translated] [-Names basic,cube,...] [-SkipBuild]
#
# Step 1 (unless -SkipBuild): tools/gskit-cross.sh in the build container (one container) builds
# each example for x86_64-windows and runs its Linux binary -> out\gskit-cross\<mode>\<name>\.
# Step 2: runs <name>.exe natively with the same flags on a fresh copy of the host dir, then
# compares hash.json byte for byte and the sha256 of every dumped frame PNG with the Linux run.
# Writes out\gskit-cross\<mode>\summary.md; exits 0 only if every example matches.
param(
    [ValidateSet('interp', 'translated')][string]$Mode = 'interp',
    [string[]]$Names = @('alpha', 'atlas', 'basic', 'bigtex', 'clut', 'clutcsm', 'coverflow', 'cube', 'fb',
        'fhdbg', 'font', 'fontm', 'hires', 'modetest', 'modetesthires', 'pixelperfect', 'png-texture',
        'texstream', 'textures', 'vsync'),
    [int]$Frames = 120,
    [switch]$SkipBuild,
    [string]$Recomp = '/work/build/linux-release/recomp',
    [string]$GateBuild = '',
    [int]$Jobs = 2
)
$ErrorActionPreference = 'Stop'
$Names = @($Names | ForEach-Object { $_ -split "," } | Where-Object { $_ })  # pwsh -File passes a,b as one string
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
if (-not $GateBuild) { $GateBuild = "/work/build/gskit-gate/$Mode" }
if (-not $SkipBuild) {
    & docker compose run --rm -e RECOMP=$Recomp -e GATE_BUILD=$GateBuild -e RECOMP_JOBS=$Jobs -e FRAMES=$Frames `
        build sh tools/gskit-cross.sh $Mode @Names
    if ($LASTEXITCODE -ne 0) { throw "gskit-cross.sh exit $LASTEXITCODE" }
}
$base = Join-Path $root "out\gskit-cross\$Mode"
$rows = @()
$ok = 0
foreach ($n in $Names) {
    $o = Join-Path $base $n
    $exe = Join-Path $o "$n.exe"
    if (-not (Test-Path $exe) -or -not (Test-Path (Join-Path $o 'linux.hash.json'))) {
        $rows += "| $n | NO_BUILD | - | - | - | - | - |"; continue
    }
    $hd = Join-Path ([System.IO.Path]::GetTempPath()) ("gskit-cross-" + [guid]::NewGuid())
    New-Item -ItemType Directory $hd | Out-Null
    $src = Join-Path $root "tests\elf\bin\gskit\host\$n"
    if (Test-Path $src) { Copy-Item -Recurse -Path (Join-Path $src '*') -Destination $hd }
    $dumpDir = Join-Path $o 'win-frames'
    Remove-Item -Recurse -Force $dumpDir -ErrorAction SilentlyContinue
    $gameArgs = @('--headless') + $(if ($Mode -eq 'interp') { @('--no-translate') } else { @() }) +
        @('--frames', $Frames, '--deterministic', '--host-dir', $hd, '--hash-out', (Join-Path $o 'win.hash.json'),
          '--dump-dir', $dumpDir)
    $t0 = Get-Date
    $p = Start-Process -FilePath $exe -ArgumentList $gameArgs -WorkingDirectory $hd -NoNewWindow -Wait -PassThru `
        -RedirectStandardOutput (Join-Path $o 'win.out') -RedirectStandardError (Join-Path $o 'win.err')
    $secs = '{0:N1}' -f ((Get-Date) - $t0).TotalSeconds
    Remove-Item -Recurse -Force $hd
    $lh = (Get-FileHash (Join-Path $o 'linux.hash.json')).Hash.ToLower()
    $wh = if (Test-Path (Join-Path $o 'win.hash.json')) { (Get-FileHash (Join-Path $o 'win.hash.json')).Hash.ToLower() } else { '-' }
    # Same line format as sha256sum in tools/gskit-cross.sh.
    $winSums = @(Get-ChildItem $dumpDir -Filter *.png | Sort-Object Name |
        ForEach-Object { "$((Get-FileHash $_.FullName).Hash.ToLower())  $($_.Name)" })
    $winSums | Set-Content -Encoding ascii (Join-Path $o 'win.frames.sha256')
    Remove-Item -Recurse -Force $dumpDir
    $linSums = @(Get-Content (Join-Path $o 'linux.frames.sha256'))
    $framesSame = ($linSums.Count -gt 0) -and (($linSums -join "`n") -ceq ($winSums -join "`n"))
    $linRc = (Get-Content (Join-Path $o 'linux.rc')).Trim()
    $cov = (Get-Content (Join-Path $o 'build.json') -Raw | ConvertFrom-Json).coverage
    $pass = ($lh -eq $wh) -and $framesSame -and ($p.ExitCode -eq 0) -and ($linRc -eq '0')
    if ($pass) { $ok++ }
    $rows += "| $n | $(if ($pass) { 'SAME' } else { 'DIFF' }) | $($lh.Substring(0, 16)) | $(if ($lh -eq $wh) { 'yes' } else { 'NO' }) | $($winSums.Count)/$($linSums.Count) $(if ($framesSame) { 'yes' } else { 'NO' }) | linux $linRc / win $($p.ExitCode) ($secs s) | $('{0:P2}' -f $cov) |"
}
$md = @("# gsKit cross-host, mode $Mode", '',
    "Windows-native .exe vs the Linux binary of the same build: --headless --frames $Frames --deterministic --hash-out --dump-dir.", '',
    '| name | result | linux hash.json sha256 | hash.json equal | frame PNGs win/linux, equal | exit (win time) | coverage |',
    '|---|---|---|---|---|---|---|') + $rows + @('', "gskit-cross: $Mode $ok/$($Names.Count) same")
$md | Set-Content -Encoding utf8 (Join-Path $base 'summary.md')
$md
if ($ok -ne $Names.Count) { exit 1 }
