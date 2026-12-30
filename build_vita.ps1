param(
    [ValidateSet("all", "librw", "deps", "clean")]
    [string]$Target = "all",
    [int]$Jobs = [Environment]::ProcessorCount,
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$VitaSdk = if ($env:VITASDK) { $env:VITASDK } else { "C:\vitasdk" }
$BinDir = Join-Path $VitaSdk "bin"
$Prefix = "arm-vita-eabi"
$env:VITASDK = $VitaSdk
$env:PATH = "$BinDir;$env:PATH"

$CC  = Join-Path $BinDir "$Prefix-gcc.exe"
$CXX = Join-Path $BinDir "$Prefix-g++.exe"
$AR  = Join-Path $BinDir "$Prefix-gcc-ar.exe"
$STRIP = Join-Path $BinDir "$Prefix-strip.exe"
$VitaElfCreate = Join-Path $BinDir "vita-elf-create.exe"
$VitaMakeFself = Join-Path $BinDir "vita-make-fself.exe"
$VitaMksfoex   = Join-Path $BinDir "vita-mksfoex.exe"
$VitaPackVpk   = Join-Path $BinDir "vita-pack-vpk.exe"

$BuildDir = Join-Path $Root "build_vita"
$VitaGlSrc = Join-Path $Root "vendor\vitaGL"
$VitaGlObj = Join-Path $BuildDir "vitagl_obj"
$VitaGlA   = Join-Path $BuildDir "libvitaGL.a"
$LibRwSrc = Join-Path $Root "vendor\librw-vita"
$LibRwObj = Join-Path $BuildDir "librw_obj"
$LibRwA   = Join-Path $BuildDir "librw.a"
$Re3Obj   = Join-Path $BuildDir "re3_obj"

$VitaGlRepo   = "https://github.com/Rinnegatamante/vitaGL.git"
$VitaGlCommit = "0346b5fb3c2dbaef4cc8ab55073a4bf8dbdd2c9c"
$VitaGlPatch  = Join-Path $Root "vita\patches\vitaGL.patch"

$LibRwRepo    = "https://github.com/Rinnegatamante/librw-vita.git"
$LibRwCommit  = "5e14b3f8123f8b950917ae46748dd655c723b09f"
$LibRwPatch   = Join-Path $Root "vita\patches\librw-vita.patch"

function Ensure-VendorRepo {
    param(
        [string]$Name,
        [string]$Url,
        [string]$Commit,
        [string]$DestDir,
        [string]$PatchFile,
        [string]$SentinelRel
    )
    $sentinel = Join-Path $DestDir $SentinelRel
    if (Test-Path $sentinel) { return }

    Write-Host "[$Name] Not found locally - cloning pinned commit $Commit..."
    if (Test-Path $DestDir) { Remove-Item -Recurse -Force $DestDir }
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $DestDir) | Out-Null

    & git clone $Url $DestDir
    if ($LASTEXITCODE -ne 0) { throw "Failed to clone $Name from $Url" }

    & git -C $DestDir checkout --detach $Commit
    if ($LASTEXITCODE -ne 0) { throw "Failed to checkout $Name commit $Commit" }

    if (Test-Path $PatchFile) {
        Write-Host "[$Name] Applying patch $(Split-Path -Leaf $PatchFile)..."
        & git -C $DestDir apply --whitespace=nowarn $PatchFile
        if ($LASTEXITCODE -ne 0) { throw "Failed to apply patch $PatchFile to $Name" }
    }
}

function Ensure-AllVendorDeps {
    Ensure-VendorRepo -Name "vitaGL" -Url $VitaGlRepo -Commit $VitaGlCommit -DestDir $VitaGlSrc -PatchFile $VitaGlPatch -SentinelRel "source\vitaGL.h"
    Ensure-VendorRepo -Name "librw-vita" -Url $LibRwRepo -Commit $LibRwCommit -DestDir $LibRwSrc -PatchFile $LibRwPatch -SentinelRel "rw.h"
}

$AppTarget = "GTA3"
$TitleId   = "GTA300000"
$TitleName = "Grand Theft Auto III"
$ArchFlags = @("-mtune=cortex-a9", "-march=armv7-a", "-mfpu=neon", "-mfloat-abi=hard")

function Test-NeedsRebuild {
    param([string]$Src, [string]$Obj, [string]$Dep)
    if ($Force -or -not (Test-Path $Obj)) { return $true }
    $objTime = (Get-Item $Obj).LastWriteTimeUtc
    if ((Get-Item $Src).LastWriteTimeUtc -gt $objTime) { return $true }
    if (Test-Path $Dep) {
        try {
            $raw = [IO.File]::ReadAllText($Dep) -replace "\\\r?\n", " "
            $idx = $raw.IndexOf(':')
            if ($idx -ge 0) {
                $deps = $raw.Substring($idx + 1).Trim() -split '\s+'
                foreach ($d in $deps) {
                    if ($d -and (Test-Path $d) -and (Get-Item $d).LastWriteTimeUtc -gt $objTime) {
                        return $true
                    }
                }
            }
        } catch { return $true }
    }
    return $false
}

function Invoke-CompileBatch {
    param([array]$Tasks, [string]$Label)
    $toBuild = @($Tasks | Where-Object { $_.Rebuild })
    $skipped = $Tasks.Count - $toBuild.Count
    Write-Host "[$Label] $($toBuild.Count) to compile, $skipped up-to-date (jobs=$Jobs)"
    if ($toBuild.Count -eq 0) { return $true }

    $sw = [Diagnostics.Stopwatch]::StartNew()
    $pool = [RunspaceFactory]::CreateRunspacePool(1, $Jobs)
    $pool.Open()

    $workerScript = {
        param($Compiler, $ArgsList, $WorkDir, $ObjPath, $BinPath, $SdkPath, $RelSrc)
        $dir = Split-Path -Parent $ObjPath
        if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
        $psi = New-Object Diagnostics.ProcessStartInfo
        $psi.FileName = $Compiler
        $psi.WorkingDirectory = $WorkDir
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.CreateNoWindow = $true
        $psi.EnvironmentVariables["VITASDK"] = $SdkPath
        $psi.EnvironmentVariables["PATH"] = "$BinPath;" + $psi.EnvironmentVariables["PATH"]
        $escaped = $ArgsList | ForEach-Object {
            if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ }
        }
        $psi.Arguments = $escaped -join ' '
        $p = [Diagnostics.Process]::Start($psi)
        $outTask = $p.StandardOutput.ReadToEndAsync()
        $errTask = $p.StandardError.ReadToEndAsync()
        $p.WaitForExit()
        $out = $outTask.GetAwaiter().GetResult()
        $err = $errTask.GetAwaiter().GetResult()
        [PSCustomObject]@{
            RelSrc = $RelSrc
            ExitCode = $p.ExitCode
            StdOut = $out
            StdErr = $err
        }
    }

    $handles = @()
    foreach ($t in $toBuild) {
        $ps = [PowerShell]::Create()
        $ps.RunspacePool = $pool
        [void]$ps.AddScript($workerScript).
            AddArgument($t.Compiler).
            AddArgument($t.Args).
            AddArgument($Root).
            AddArgument($t.Obj).
            AddArgument($BinDir).
            AddArgument($VitaSdk).
            AddArgument($t.RelSrc)
        $handles += [PSCustomObject]@{ PS = $ps; Async = $ps.BeginInvoke() }
    }

    $errors = @()
    $done = 0
    foreach ($h in $handles) {
        $res = $h.PS.EndInvoke($h.Async)
        $h.PS.Dispose()
        $done++
        if ($res.ExitCode -ne 0) {
            $errors += $res
            Write-Host "  FAIL [$done/$($toBuild.Count)] $($res.RelSrc)"
        } elseif (($done % 25 -eq 0) -or ($done -eq $toBuild.Count)) {
            Write-Host ("  OK   [{0}/{1}] ({2:N1}s)" -f $done, $toBuild.Count, $sw.Elapsed.TotalSeconds)
        }
    }
    $pool.Close()
    $pool.Dispose()

    if ($errors.Count -gt 0) {
        Write-Host "`n[$Label] $($errors.Count) file(s) failed:"
        foreach ($e in ($errors | Select-Object -First 8)) {
            Write-Host "--- $($e.RelSrc) ---"
            if ($e.StdOut.Trim()) { Write-Host $e.StdOut.Trim() }
            if ($e.StdErr.Trim()) { Write-Host $e.StdErr.Trim() }
        }
        return $false
    }
    Write-Host ("[$Label] Compiled {0} files in {1:N1}s" -f $toBuild.Count, $sw.Elapsed.TotalSeconds)
    return $true
}

function Build-VitaGL {
    Ensure-AllVendorDeps
    $srcDirs = @("source", "source\utils", "source\utils\preprocessor") | ForEach-Object { Join-Path $VitaGlSrc $_ }
    $sources = @()
    foreach ($d in $srcDirs) {
        if (Test-Path $d) {
            $sources += Get-ChildItem $d -File | Where-Object { $_.Extension -in ".c", ".cpp" } | Sort-Object Name
        }
    }

    $common = @(
        "-g", "-O3", "-ffast-math", "-mtune=cortex-a9", "-mfpu=neon", "-mfloat-abi=hard",
        "-mfp16-format=ieee",
        "-Wno-incompatible-pointer-types", "-Wno-stringop-overflow", "-Wno-deprecated-declarations",
        "-DENABLE_LEGACY_PIPELINE", "-DSKIP_SPLASHSCREEN", "-DSKIP_ERROR_HANDLING",
        "-DHAVE_CUSTOM_HEAP", "-DTEXTURES_SPEEDHACK", "-DSAMPLERS_SPEEDHACK",
        "-DMATH_SPEEDHACK", "-DINDICES_SPEEDHACK",
        '-DVGL_GIT_HASH=\"re3vita\"',
        "-I$VitaGlSrc\source"
    )

    $tasks = @()
    $objs = @()
    foreach ($s in $sources) {
        $rel = $s.FullName.Substring($VitaGlSrc.Length + 1)
        $obj = Join-Path $VitaGlObj ([IO.Path]::ChangeExtension($rel, ".o"))
        $dep = [IO.Path]::ChangeExtension($obj, ".d")
        $objs += $obj
        $isCpp = $s.Extension -eq ".cpp"
        $compiler = if ($isCpp) { $CXX } else { $CC }
        $extra = if ($isCpp) { @("-fexceptions", "-std=gnu++11", "-Wno-write-strings") } else { @() }
        $argsList = $common + $extra + @("-MMD", "-MF", $dep, "-c", $s.FullName, "-o", $obj)
        $tasks += [PSCustomObject]@{
            RelSrc = "vendor\vitaGL\$rel"
            Obj = $obj
            Compiler = $compiler
            Args = $argsList
            Rebuild = (Test-NeedsRebuild -Src $s.FullName -Obj $obj -Dep $dep)
        }
    }

    if (-not (Invoke-CompileBatch -Tasks $tasks -Label "vitaGL")) { return $false }

    $needAr = $Force -or -not (Test-Path $VitaGlA)
    if (-not $needAr) {
        $aTime = (Get-Item $VitaGlA).LastWriteTimeUtc
        foreach ($o in $objs) {
            if ((Get-Item $o).LastWriteTimeUtc -gt $aTime) { $needAr = $true; break }
        }
    }
    if ($needAr) {
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
        if (Test-Path $VitaGlA) { Remove-Item -Force $VitaGlA }
        & $AR -rc $VitaGlA @objs
        if ($LASTEXITCODE -ne 0) { throw "vitaGL archive failed" }
        Write-Host "[vitaGL] Built libvitaGL.a ($((Get-Item $VitaGlA).Length) bytes)"
    } else {
        Write-Host "[vitaGL] libvitaGL.a up-to-date"
    }
    return $true
}

function Build-LibRw {
    Ensure-AllVendorDeps
    $srcDirs = @("src", "src\d3d", "src\gl", "src\lodepng", "src\ps2") | ForEach-Object { Join-Path $LibRwSrc $_ }
    $sources = @()
    foreach ($d in $srcDirs) {
        $sources += Get-ChildItem $d -File | Where-Object { $_.Extension -in ".c", ".cpp", ".S" } | Sort-Object Name
    }

    $common = @(
        "-g", "-fno-short-enums", "-fno-optimize-sibling-calls", "-O3",
        "-fsingle-precision-constant", "-ffast-math"
    ) + $ArchFlags + @(
        "-DPSP2", "-DNDEBUG", "-DRW_GL3", "-DLIBRW_GLAD",
        "-Dmemcpy_neon=sceClibMemcpy",
        "-I$VitaGlSrc\source",
        "-I$LibRwSrc", "-I$LibRwSrc\src",
        "-Wno-narrowing", "-Wno-deprecated-declarations"
    )

    $tasks = @()
    $objs = @()
    foreach ($s in $sources) {
        $rel = $s.FullName.Substring($LibRwSrc.Length + 1)
        $obj = Join-Path $LibRwObj ([IO.Path]::ChangeExtension($rel, ".o"))
        $dep = [IO.Path]::ChangeExtension($obj, ".d")
        $objs += $obj
        $isCpp = $s.Extension -eq ".cpp"
        $compiler = if ($isCpp) { $CXX } else { $CC }
        $extra = if ($isCpp) { @("-std=gnu++14", "-fno-rtti", "-fno-exceptions") } else { @() }
        $argsList = $common + $extra + @("-MMD", "-MF", $dep, "-c", $s.FullName, "-o", $obj)
        $tasks += [PSCustomObject]@{
            RelSrc = "vendor\librw-vita\$rel"
            Obj = $obj
            Compiler = $compiler
            Args = $argsList
            Rebuild = (Test-NeedsRebuild -Src $s.FullName -Obj $obj -Dep $dep)
        }
    }

    if (-not (Invoke-CompileBatch -Tasks $tasks -Label "librw-vita")) { return $false }

    $needAr = $Force -or -not (Test-Path $LibRwA)
    if (-not $needAr) {
        $aTime = (Get-Item $LibRwA).LastWriteTimeUtc
        foreach ($o in $objs) {
            if ((Get-Item $o).LastWriteTimeUtc -gt $aTime) { $needAr = $true; break }
        }
    }
    if ($needAr) {
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
        if (Test-Path $LibRwA) { Remove-Item -Force $LibRwA }
        & $AR -rc $LibRwA @objs
        if ($LASTEXITCODE -ne 0) { throw "librw-vita archive failed" }
        Write-Host "[librw-vita] Built librw.a ($((Get-Item $LibRwA).Length) bytes)"
    } else {
        Write-Host "[librw-vita] librw.a up-to-date"
    }
    return $true
}

function Build-Re3 {
    if (-not (Build-VitaGL)) { return $false }
    if (-not (Build-LibRw)) { return $false }

    $relDirs = @(
        "src", "src\animation", "src\audio", "src\audio\oal", "src\audio\eax",
        "src\buildings", "src\collision", "src\control", "src\core", "src\entities",
        "src\extras", "src\fakerw", "src\math", "src\modelinfo", "src\objects",
        "src\peds", "src\renderer", "src\rw", "src\save", "src\skel",
        "src\skel\vita", "src\text", "src\vehicles", "src\weapons"
    )
    $exclude = @("CdStream.cpp", "sampman_miles.cpp", "sampman_null.cpp", "win.cpp", "win_gamepad.cpp")

    $sources = @()
    $incFlags = @()
    foreach ($rd in $relDirs) {
        $full = Join-Path $Root $rd
        if (Test-Path $full) {
            $incFlags += "-I$full"
            $sources += Get-ChildItem $full -File | Where-Object {
                ($_.Extension -in ".c", ".cpp") -and ($_.Name -notin $exclude)
            } | Sort-Object Name
        }
    }
    $incFlags += "-I$LibRwSrc"
    $incFlags += "-I$Root\vendor\pl_mpeg"
    $incFlags += "-I$VitaSdk\$Prefix\include\AL"

    $common = @(
        "-g", "-fno-short-enums", "-fno-optimize-sibling-calls", "-O3",
        "-ftree-vectorize", "-fsingle-precision-constant", "-ffast-math"
    ) + $ArchFlags + @(
        "-DPSP2", "-DMASTER", "-DFINAL", "-DNDEBUG", "-DLIBRW", "-DRW_GL3",
        "-DAUDIO_OAL", "-DLIBRW_GLAD"
    ) + $incFlags + @(
        "-Wno-narrowing", "-Wno-write-strings", "-Wno-deprecated-declarations",
        "-Wno-format-security", "-Wno-unused-result"
    )

    $tasks = @()
    $objs = @()
    foreach ($s in $sources) {
        $rel = $s.FullName.Substring($Root.Length + 1)
        $obj = Join-Path $Re3Obj ([IO.Path]::ChangeExtension($rel, ".o"))
        $dep = [IO.Path]::ChangeExtension($obj, ".d")
        $objs += $obj
        $isCpp = $s.Extension -eq ".cpp"
        $compiler = if ($isCpp) { $CXX } else { $CC }
        $extra = if ($isCpp) { @("-std=gnu++14", "-fno-rtti", "-fno-exceptions") } else { @() }
        $argsList = $common + $extra + @("-MMD", "-MF", $dep, "-c", $s.FullName, "-o", $obj)
        $tasks += [PSCustomObject]@{
            RelSrc = $rel
            Obj = $obj
            Compiler = $compiler
            Args = $argsList
            Rebuild = (Test-NeedsRebuild -Src $s.FullName -Obj $obj -Dep $dep)
        }
    }

    if (-not (Invoke-CompileBatch -Tasks $tasks -Label "re3-vita")) { return $false }

    $elf        = Join-Path $BuildDir "$AppTarget.elf"
    $unstripped = Join-Path $BuildDir "$AppTarget.unstripped.elf"
    $velf       = Join-Path $BuildDir "$AppTarget.velf"
    $eboot      = Join-Path $BuildDir "eboot.bin"
    $sfo        = Join-Path $BuildDir "param.sfo"
    $vpk        = Join-Path $BuildDir "$AppTarget.vpk"
    $rsp        = Join-Path $BuildDir "objs.rsp"

    ($objs | ForEach-Object { '"' + ($_ -replace '\\', '/') + '"' }) | Set-Content -Path $rsp -Encoding ASCII

    $libs = @(
        $LibRwA,
        "-lopenal", "-lmpg123", "-lopusfile", "-lopus", "-logg",
        $VitaGlA, "-lvitaShaRK", "-lSceShaccCgExt", "-ltaihen_stub", "-lmathneon",
        "-lSceAppMgr_stub", "-lSceAppUtil_stub", "-lSceAudio_stub", "-lSceAudioIn_stub",
        "-lSceCommonDialog_stub", "-lSceCtrl_stub", "-lSceDisplay_stub",
        "-lSceGxm_stub", "-lSceHid_stub", "-lSceIme_stub", "-lSceKernelDmacMgr_stub", "-lSceLibKernel_stub",
        "-lScePower_stub", "-lSceShaccCg_stub", "-lSceSysmodule_stub",
        "-lSceTouch_stub", "-lpthread", "-lm", "-lc"
    )

    Write-Host "[re3-vita] Linking ELF..."
    & $CXX "-g" "-Wl,-q" "-Wl,--no-enum-size-warning" @ArchFlags "@$rsp" @libs "-o" $elf
    if ($LASTEXITCODE -ne 0) { throw "Link failed" }

    Copy-Item -Force $elf $unstripped
    & $STRIP -g $elf
    if ($LASTEXITCODE -ne 0) { throw "Strip failed" }

    Write-Host "[re3-vita] Creating VELF and eboot.bin..."
    & $VitaElfCreate $elf $velf
    if ($LASTEXITCODE -ne 0) { throw "vita-elf-create failed" }

    & $VitaMakeFself -c -s $velf $eboot
    if ($LASTEXITCODE -ne 0) { throw "vita-make-fself failed" }

    & $VitaMksfoex -s "TITLE_ID=$TitleId" -d "ATTRIBUTE2=12" $TitleName $sfo
    if ($LASTEXITCODE -ne 0) { throw "vita-mksfoex failed" }

    $packArgs = @("-s", $sfo, "-b", $eboot)
    $sceSys = Join-Path $Root "vita\sce_sys"
    if (Test-Path $sceSys) {
        $vitaDir = Join-Path $Root "vita"
        foreach ($asset in (Get-ChildItem $sceSys -Recurse -File | Sort-Object FullName)) {
            if ($asset.Name.ToLower() -ne "param.sfo") {
                $rel = ($asset.FullName.Substring($vitaDir.Length + 1)) -replace '\\', '/'
                $packArgs += @("-a", "$($asset.FullName)=$rel")
            }
        }
    }
    $packArgs += $vpk

    & $VitaPackVpk @packArgs
    if ($LASTEXITCODE -ne 0) { throw "vita-pack-vpk failed" }

    Write-Host "[re3-vita] SUCCESS: $vpk ($((Get-Item $vpk).Length) bytes)"
    return $true
}

if ($Target -eq "clean") {
    if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir }
    Write-Host "Cleaned build_vita/"
    exit 0
} elseif ($Target -eq "deps") {
    Ensure-AllVendorDeps
    Write-Host "Vendor dependencies ready."
    exit 0
} elseif ($Target -eq "librw") {
    if (Build-LibRw) { exit 0 } else { exit 1 }
} else {
    if (Build-Re3) { exit 0 } else { exit 1 }
}
