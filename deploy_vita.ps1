param(
    [string]$PcGta3Dir = "D:\SteamLibrary\steamapps\common\Grand Theft Auto 3",
    [string]$VpkPath = (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) "build_vita\GTA3.vpk"),
    [string]$VitaCtlPath = "C:\Users\aditya\.gemini\antigravity\scratch\ps-vita\scripts\vita-ctl.ps1",
    [string]$SaveBackupDir = "C:\Users\aditya\.gemini\antigravity\scratch\ps-vita\backups\saves\gta3",
    [switch]$VpkOnly,
    [switch]$SkipData,
    [switch]$SkipSaves,
    [string]$Port = $env:VCUSB_PORT
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression.FileSystem

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$GamefilesDir = Join-Path $Root "gamefiles"

# Load VitaCompanionUsb type from vita-ctl.ps1 without running its main body
if (-not ("VitaCompanionUsb" -as [type])) {
    $src = Get-Content $VitaCtlPath -Raw
    if ($src -match '(?s)\$usbSource\s*=\s*@"\r?\n(.*?)\r?\n"@') {
        Add-Type -TypeDefinition $Matches[1] -Language CSharp
    } else {
        throw "Could not extract VitaCompanionUsb class from $VitaCtlPath"
    }
}

$createdDirs = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
function Ensure-VitaDir {
    param($Vita, [string]$RemoteDir)
    $clean = ($RemoteDir -replace '\\', '/').TrimEnd('/')
    if ($createdDirs.Contains($clean)) { return }
    # Walk segments after ux0:
    if ($clean -match '^([a-zA-Z0-9]+:)(.*)$') {
        $dev = $Matches[1]
        $rest = $Matches[2].TrimStart('/')
        $cur = $dev
        foreach ($seg in ($rest -split '/')) {
            if (-not $seg) { continue }
            $cur = if ($cur.EndsWith(':')) { "$cur$seg" } else { "$cur/$seg" }
            if (-not $createdDirs.Contains($cur)) {
                try { [void]$Vita.Request([VitaCompanionUsb]::OP_MKDIR, $cur, 0, 0, 10.0) } catch {}
                [void]$createdDirs.Add($cur)
            }
        }
    }
}

function Upload-FileList {
    param($Vita, [array]$Pairs, [string]$Label)
    $totalBytes = ($Pairs | Measure-Object -Property Size -Sum).Sum
    if (-not $totalBytes) { $totalBytes = 0 }
    Write-Host ("[{0}] Uploading {1} files ({2:N1} MB)..." -f $Label, $Pairs.Count, ($totalBytes / 1MB))
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $doneBytes = [int64]0
    $i = 0
    foreach ($p in $Pairs) {
        $i++
        $remoteParent = $p.Remote.Substring(0, $p.Remote.LastIndexOf('/'))
        Ensure-VitaDir $Vita $remoteParent
        [void]$Vita.PutFile($p.Local, $p.Remote)
        $doneBytes += $p.Size
        if (($i % 25 -eq 0) -or ($i -eq $Pairs.Count) -or ($p.Size -ge 20MB)) {
            $mbps = if ($sw.Elapsed.TotalSeconds -gt 0.05) { ($doneBytes / 1MB) / $sw.Elapsed.TotalSeconds } else { 0 }
            Write-Host ("  [{0}/{1}] {2:N1}/{3:N1} MB ({4:N2} MB/s) - {5}" -f $i, $Pairs.Count, ($doneBytes / 1MB), ($totalBytes / 1MB), $mbps, $p.Remote)
        }
    }
    Write-Host ("[{0}] Done in {1:N1}s" -f $Label, $sw.Elapsed.TotalSeconds)
}

$vita = New-Object VitaCompanionUsb($Port)
try {
    $ver = $vita.Command("version").Trim()
    Write-Host "Connected over USB ($($vita.PortName)): $ver"
    try { [void]$vita.Command("nosleep on") } catch {}

    # 1. Extract and promote GTA3.vpk
    if (-not (Test-Path $VpkPath)) { throw "VPK not found: $VpkPath" }
    $stageDir = Join-Path $Root "build_vita\vpk_stage"
    if (Test-Path $stageDir) { Remove-Item -Recurse -Force $stageDir }
    [IO.Compression.ZipFile]::ExtractToDirectory($VpkPath, $stageDir)

    $remotePkg = "ux0:temp/gta3_pkg"
    Ensure-VitaDir $vita "ux0:temp"
    Ensure-VitaDir $vita $remotePkg

    $pkgPairs = @()
    foreach ($f in (Get-ChildItem $stageDir -Recurse -File | Sort-Object FullName)) {
        $rel = ($f.FullName.Substring($stageDir.Length + 1)) -replace '\\', '/'
        $pkgPairs += [PSCustomObject]@{ Local = $f.FullName; Remote = "$remotePkg/$rel"; Size = $f.Length }
    }
    Upload-FileList $vita $pkgPairs "VPK"

    try { [void]$vita.Command("quit") } catch {}
    Write-Host "[VPK] Promoting $remotePkg to LiveArea..."
    $promOut = $vita.Command("promote $remotePkg").Trim()
    Write-Host "[VPK] promote output: $promOut"
    if ($promOut -match "Error:") {
        Write-Host "[VPK] App already promoted; updating ux0:app/GTA300000/eboot.bin directly..."
        $ebootLocal = Join-Path $stageDir "eboot.bin"
        [void]$vita.PutFile($ebootLocal, "ux0:app/GTA300000/eboot.bin")
        Write-Host "[VPK] Updated ux0:app/GTA300000/eboot.bin"
    }

    if (-not $VpkOnly) {
        # 2. Upload PC GTA III assets + gamefiles overlay
        if (-not $SkipData) {
            if (-not (Test-Path $PcGta3Dir)) { throw "PC GTA III directory not found: $PcGta3Dir" }
            $dataMap = @{}
            $folders = @("anim", "audio", "data", "models", "TEXT", "txd")
            foreach ($dirName in $folders) {
                $srcDir = Join-Path $PcGta3Dir $dirName
                if (-not (Test-Path $srcDir)) { continue }
                foreach ($f in (Get-ChildItem $srcDir -Recurse -File)) {
                    $ext = $f.Extension.ToLowerInvariant()
                    $nameLower = $f.Name.ToLowerInvariant()
                    # Skip PC/PS2 platform caches and unneeded PS2 VB audio
                    if ($dirName -eq "audio" -and ($ext -eq ".vb" -or $nameLower -eq "sound.cache")) { continue }
                    if ($dirName -eq "models" -and ($nameLower -eq "txd.img" -or $nameLower -eq "txd.dir")) { continue }
                    if ($dirName -eq "data" -and $nameLower -eq "caps.dat") { continue }
                    $rel = ($f.FullName.Substring($PcGta3Dir.Length + 1)) -replace '\\', '/'
                    $dataMap[$rel.ToLowerInvariant()] = [PSCustomObject]@{
                        Local = $f.FullName
                        Remote = "ux0:data/gta3/$rel"
                        Size = $f.Length
                    }
                }
            }
            # Overlay re3 gamefiles/ (menu.txd, frontend_ds4.txd, ps3btns.txd, TEXT/*.gxt, PARTICLE.CFG, etc.)
            if (Test-Path $GamefilesDir) {
                foreach ($f in (Get-ChildItem $GamefilesDir -Recurse -File)) {
                    $rel = ($f.FullName.Substring($GamefilesDir.Length + 1)) -replace '\\', '/'
                    if ($rel -match '^(gamecontrollerdb\.txt|neo/)') { continue }
                    $dataMap[$rel.ToLowerInvariant()] = [PSCustomObject]@{
                        Local = $f.FullName
                        Remote = "ux0:data/gta3/$rel"
                        Size = $f.Length
                    }
                }
            }
            $dataPairs = @($dataMap.Values | Sort-Object Remote)
            Upload-FileList $vita $dataPairs "GameData"
        }

        # 3. Backup and upload PC save files (GTA3sf*.b)
        if (-not $SkipSaves) {
            $userfiles = Join-Path $PcGta3Dir "userfiles"
            $saves = @(Get-ChildItem $userfiles -Filter "GTA3sf*.b" -File -ErrorAction SilentlyContinue | Sort-Object Name)
            if ($saves.Count -gt 0) {
                $ts = Get-Date -Format "yyyy-MM-dd_HH-mm-ss"
                $bk = Join-Path $SaveBackupDir $ts
                New-Item -ItemType Directory -Force -Path $bk | Out-Null
                $savePairs = @()
                foreach ($s in $saves) {
                    Copy-Item -Force $s.FullName (Join-Path $bk $s.Name)
                    $savePairs += [PSCustomObject]@{
                        Local = $s.FullName
                        Remote = "ux0:data/gta3/userfiles/$($s.Name)"
                        Size = $s.Length
                    }
                }
                Write-Host "[Saves] Backed up $($saves.Count) save file(s) to $bk"
                Upload-FileList $vita $savePairs "Saves"
            } else {
                Write-Host "[Saves] No GTA3sf*.b files found in $userfiles"
            }
        }
    }
} finally {
    try { [void]$vita.Command("nosleep off") } catch {}
    $vita.Dispose()
}
