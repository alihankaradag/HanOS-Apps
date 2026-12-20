$ErrorActionPreference = "Stop"

$Root = $PSScriptRoot
$Zig = "$env:LOCALAPPDATA\Microsoft\WinGet\Links\zig.exe"
if (-not (Test-Path $Zig)) {
    $Zig = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Filter "zig.exe" -Recurse | Select-Object -First 1).FullName
}
if (-not $Zig) { throw "zig.exe not found" }

$Cpu = "generic_rv32+m+a+c+zba+zbb+zbs"
$DistDir = Join-Path $Root "dist"
$StageRoot = Join-Path $Root "build_stage"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null
Remove-Item -Recurse -Force $StageRoot -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $StageRoot | Out-Null

$AppsList = @()

foreach ($dir in (Get-ChildItem (Join-Path $Root "apps") -Directory | Sort-Object Name)) {
    $manifestPath = Join-Path $dir.FullName "manifest.json"
    if (-not (Test-Path $manifestPath)) { continue }

    $meta = Get-Content -Raw $manifestPath | ConvertFrom-Json
    $id = $meta.id
    Write-Host "Building HanOS App: $($meta.name) ($id v$($meta.version))..." -ForegroundColor Cyan

    $stage = Join-Path $StageRoot $id
    New-Item -ItemType Directory -Force -Path $stage | Out-Null
    Copy-Item $manifestPath (Join-Path $stage "manifest.json")

    $appC = Join-Path $dir.FullName "app.c"
    if (Test-Path $appC) {
        $outSo = Join-Path $stage "app.so"
        & $Zig cc -target riscv32-linux-musl "-mcpu=$Cpu" -O3 -shared -fPIC -s -Wall -I (Join-Path $Root "sdk") $appC -o $outSo
        if ($LASTEXITCODE -ne 0) { throw "Failed building $appC" }
    }

    $daemonC = Join-Path $dir.FullName "handeskd.c"
    if (Test-Path $daemonC) {
        $outBin = Join-Path $stage "handeskd"
        & $Zig cc -target riscv32-linux-musl "-mcpu=$Cpu" -O3 -dynamic "-Wl,--dynamic-linker=/lib/ld-musl-riscv32-sf.so.1" -s -Wall $daemonC -o $outBin
        if ($LASTEXITCODE -ne 0) { throw "Failed building $daemonC" }
    }

    $hapPath = Join-Path $DistDir "$id.hap"
    if (Test-Path $hapPath) { Remove-Item -Force $hapPath }

    # Create standard gzip-compressed tar archive (.hap) using Python (guaranteed POSIX tar + LF-clean)
    python -c "
import tarfile, os
stage = r'$stage'
out = r'$hapPath'
with tarfile.open(out, 'w:gz', format=tarfile.USTAR_FORMAT) as tf:
    for fn in sorted(os.listdir(stage)):
        full = os.path.join(stage, fn)
        ti = tf.gettarinfo(full, arcname=fn)
        ti.mode = 0o755 if (fn.endswith('.so') or not '.' in fn) else 0o644
        with open(full, 'rb') as f:
            tf.addfile(ti, f)
"
    if ($LASTEXITCODE -ne 0) { throw "Failed packaging $hapPath" }

    $sha = (Get-FileHash -Algorithm SHA256 $hapPath).Hash.ToLower()
    $sizeKb = [Math]::Max(1, [int][Math]::Ceiling((Get-Item $hapPath).Length / 1024.0))
    Write-Host "  -> dist/$id.hap ($sizeKb KB, sha256=$($sha.Substring(0,12))...)" -ForegroundColor Green

    $AppsList += [ordered]@{
        id          = $meta.id
        name        = $meta.name
        version     = $meta.version
        type        = $meta.type
        category    = $meta.category
        icon        = $meta.icon
        color       = $meta.color
        min_abi     = [int]$meta.min_abi
        size_kb     = $sizeKb
        description = $meta.description
        url         = "https://raw.githubusercontent.com/alihankaradag/HanOS-Apps/main/dist/$id.hap"
        sha256      = $sha
    }
}

$IndexObj = [ordered]@{
    schema  = 1
    abi     = 1
    repo    = "alihankaradag/HanOS-Apps"
    apps    = $AppsList
}
$json = ($IndexObj | ConvertTo-Json -Depth 5) -replace '\\u0026','&'
[System.IO.File]::WriteAllText((Join-Path $Root "index.json"), ($json -replace "`r`n","`n") + "`n", (New-Object System.Text.UTF8Encoding($false)))
Remove-Item -Recurse -Force $StageRoot -ErrorAction SilentlyContinue
Write-Host "Generated index.json with $($AppsList.Count) apps!" -ForegroundColor Green
