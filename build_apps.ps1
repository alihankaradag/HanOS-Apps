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

foreach ($mf in (Get-ChildItem (Join-Path $Root "apps") -Recurse -Filter "manifest.json" | Sort-Object FullName)) {
    $dir = $mf.Directory
    $manifestPath = $mf.FullName

    $meta = Get-Content -Raw -Encoding UTF8 $manifestPath | ConvertFrom-Json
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

    $doomC = Join-Path $dir.FullName "doomgeneric_hanos.c"
    if (Test-Path $doomC) {
        $dgDir = Join-Path $Root "third_party\doomgeneric\doomgeneric"
        $dgSrcs = @(
            "dummy.c","am_map.c","doomdef.c","doomstat.c","dstrings.c","d_event.c","d_items.c","d_iwad.c","d_loop.c",
            "d_main.c","d_mode.c","d_net.c","f_finale.c","f_wipe.c","g_game.c","hu_lib.c","hu_stuff.c","info.c",
            "i_cdmus.c","i_endoom.c","i_joystick.c","i_scale.c","i_system.c","i_timer.c","memio.c",
            "m_argv.c","m_bbox.c","m_cheat.c","m_config.c","m_controls.c","m_fixed.c","m_menu.c","m_misc.c",
            "m_random.c","p_ceilng.c","p_doors.c","p_enemy.c","p_floor.c","p_inter.c","p_lights.c","p_map.c",
            "p_maputl.c","p_mobj.c","p_plats.c","p_pspr.c","p_saveg.c","p_setup.c","p_sight.c","p_spec.c",
            "p_switch.c","p_telept.c","p_tick.c","p_user.c","r_bsp.c","r_data.c","r_draw.c","r_main.c","r_plane.c",
            "r_segs.c","r_sky.c","r_things.c","sha1.c","sounds.c","statdump.c","st_lib.c","st_stuff.c","s_sound.c",
            "tables.c","v_video.c","wi_stuff.c","w_checksum.c","w_file.c","w_main.c","w_wad.c","z_zone.c",
            "i_input.c","i_video.c"
        ) | ForEach-Object { Join-Path $dgDir $_ }
        $soundC = Join-Path $dir.FullName "i_sound_hanos.c"
        $wadC   = Join-Path $dir.FullName "w_file_hanos.c"
        $outDoom = Join-Path $stage "doom"
        $dgArgs = @("cc", "-target", "riscv32-linux-musl", "-mcpu=$Cpu", "-Os", "-dynamic",
                    "-Wl,--dynamic-linker=/lib/ld-musl-riscv32-sf.so.1", "-s",
                    "-DDOOMGENERIC_RESX=320", "-DDOOMGENERIC_RESY=200", "-DNORMALUNIX", "-DLINUX", "-D_DEFAULT_SOURCE",
                    "-Wno-everything", "-I", $dgDir) + $dgSrcs + @($wadC, $soundC, $doomC, "-lpthread", "-lm", "-o", $outDoom)
        & $Zig @dgArgs
        if ($LASTEXITCODE -ne 0) { throw "Failed building DOOM" }
        $wadSrc = Join-Path $dir.FullName "doom1.wad"
        if (Test-Path $wadSrc) { Copy-Item $wadSrc (Join-Path $stage "doom1.wad") }
    }

    $nesC = Join-Path $dir.FullName "osd_hanos.c"
    if (Test-Path $nesC) {
        $nfDir = Join-Path $Root "third_party\nofrendo\components\nofrendo"
        $nfSrcs = Get-ChildItem -Path $nfDir -Recurse -Filter "*.c" | ForEach-Object { $_.FullName }
        $outNes = Join-Path $stage "nes"
        $nfArgs = @("cc", "-target", "riscv32-linux-musl", "-mcpu=$Cpu", "-O3", "-fomit-frame-pointer", "-dynamic",
                    "-Wl,--dynamic-linker=/lib/ld-musl-riscv32-sf.so.1", "-s",
                    "-DNES_VISIBLE_HEIGHT=240", "-Wno-everything",
                    "-I", $nfDir,
                    "-I", (Join-Path $nfDir "cpu"),
                    "-I", (Join-Path $nfDir "libsnss"),
                    "-I", (Join-Path $nfDir "nes"),
                    "-I", (Join-Path $nfDir "sndhrdw"),
                    "-I", (Join-Path $nfDir "mappers")) + $nfSrcs + @($nesC, "-lpthread", "-lm", "-o", $outNes)
        & $Zig @nfArgs
        if ($LASTEXITCODE -ne 0) { throw "Failed building NES emulator" }
        Get-ChildItem -Path $dir.FullName -Filter "*.nes" | ForEach-Object { Copy-Item $_.FullName (Join-Path $stage $_.Name) }
    }

    $gbC = Join-Path $dir.FullName "gb_hanos.c"
    if (Test-Path $gbC) {
        $pgbDir = Join-Path $Root "third_party\peanut_gb"
        $apuC = Join-Path $pgbDir "minigb_apu.c"
        $outGb = Join-Path $stage "gb"
        $gbArgs = @("cc", "-target", "riscv32-linux-musl", "-mcpu=$Cpu", "-O3", "-fomit-frame-pointer", "-dynamic",
                    "-Wl,--dynamic-linker=/lib/ld-musl-riscv32-sf.so.1", "-s",
                    "-DAUDIO_SAMPLE_RATE=16000", "-DMINIGB_APU_AUDIO_FORMAT_S16SYS", "-Wno-everything",
                    "-I", $pgbDir, $apuC, $gbC, "-lpthread", "-lm", "-o", $outGb)
        & $Zig @gbArgs
        if ($LASTEXITCODE -ne 0) { throw "Failed building Game Boy emulator" }
        Get-ChildItem -Path (Join-Path $dir.FullName "*") -Include "*.gb","*.gbc" -File | ForEach-Object { Copy-Item $_.FullName (Join-Path $stage $_.Name) }
    }

    $hapPath = Join-Path $DistDir "$id.hap"
    if (Test-Path $hapPath) { Remove-Item -Force $hapPath }

    # Create standard gzip-compressed tar archive (.hap) using Python (guaranteed POSIX tar + LF-clean)
    python -c "
import tarfile, gzip, os
stage = r'$stage'
out = r'$hapPath'
with open(out, 'wb') as raw_f:
    with gzip.GzipFile(filename='', mode='wb', fileobj=raw_f, mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode='w', format=tarfile.USTAR_FORMAT) as tf:
            for fn in sorted(os.listdir(stage)):
                full = os.path.join(stage, fn)
                ti = tf.gettarinfo(full, arcname=fn)
                ti.mtime = 0
                ti.uid = 0; ti.gid = 0; ti.uname = 'root'; ti.gname = 'root'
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
        hidden      = [bool]$meta.hidden
        color       = $meta.color
        min_abi     = [int]$meta.min_abi
        size_kb     = $sizeKb
        description = $meta.description
        url         = "https://raw.githubusercontent.com/alihankaradag/HanOS-Apps/main/dist/$id.hap?v=$($sha.Substring(0,8))"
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
