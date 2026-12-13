[CmdletBinding()]
param(
    [switch]$SkipTests,
    [string[]]$Proxies = @()
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$vsBuildDir = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build'
if (-not (Test-Path -LiteralPath $vsBuildDir)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($inst) {
            $vsBuildDir = Join-Path $inst 'VC\Auxiliary\Build'
        }
    }
}

$vcvars64 = Join-Path $vsBuildDir 'vcvars64.bat'
$vcvars86 = Join-Path $vsBuildDir 'vcvarsamd64_x86.bat'
if (-not (Test-Path -LiteralPath $vcvars64) -or -not (Test-Path -LiteralPath $vcvars86)) {
    throw "MSVC vcvars64.bat / vcvarsamd64_x86.bat not found under $vsBuildDir"
}

$allProxies = @(
    @{
        Name             = 'version'
        Macro            = 'TML_PROXY_VERSION'
        RequiredExports  = @('GetFileVersionInfoW', 'VerQueryValueW')
        RequiredOrdinals = @()
        ForbiddenExports = @('timeGetTime', 'DirectInput8Create', 'CreateDXGIFactory1', 'XInputGetState', 'DirectSoundCreate8', 'AlphaBlend')
    },
    @{
        Name             = 'winmm'
        Macro            = 'TML_PROXY_WINMM'
        RequiredExports  = @('timeGetTime', 'PlaySoundW')
        RequiredOrdinals = @(2)
        ForbiddenExports = @('GetFileVersionInfoW', 'DirectInput8Create', 'CreateDXGIFactory1', 'XInputGetState', 'DirectSoundCreate8', 'AlphaBlend')
    },
    @{
        Name             = 'dinput8'
        Macro            = 'TML_PROXY_DINPUT8'
        RequiredExports  = @('DirectInput8Create', 'GetdfDIJoystick')
        RequiredOrdinals = @()
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'CreateDXGIFactory1', 'XInputGetState', 'DirectSoundCreate8', 'AlphaBlend')
    },
    @{
        Name             = 'dxgi'
        Macro            = 'TML_PROXY_DXGI'
        RequiredExports  = @('CreateDXGIFactory', 'CreateDXGIFactory1')
        RequiredOrdinals = @()
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'DirectInput8Create', 'XInputGetState', 'DirectSoundCreate8', 'AlphaBlend')
    },
    @{
        Name             = 'xinput1_3'
        Macro            = 'TML_PROXY_XINPUT1_3'
        RequiredExports  = @('XInputGetState', 'XInputSetState', 'XInputGetDSoundAudioDeviceGuids')
        RequiredOrdinals = @(100, 101, 102, 103)
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'DirectInput8Create', 'CreateDXGIFactory1', 'DirectSoundCreate8', 'AlphaBlend', 'XInputGetAudioDeviceIds')
    },
    @{
        Name             = 'xinput1_4'
        Macro            = 'TML_PROXY_XINPUT1_4'
        RequiredExports  = @('XInputGetState', 'XInputSetState', 'XInputGetAudioDeviceIds')
        RequiredOrdinals = @(100, 101, 102, 103, 104, 108, 109)
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'DirectInput8Create', 'CreateDXGIFactory1', 'DirectSoundCreate8', 'AlphaBlend')
    },
    @{
        Name             = 'xinput9_1_0'
        Macro            = 'TML_PROXY_XINPUT9_1_0'
        RequiredExports  = @('XInputGetState', 'XInputSetState', 'XInputGetCapabilities')
        RequiredOrdinals = @()
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'DirectInput8Create', 'CreateDXGIFactory1', 'DirectSoundCreate8', 'AlphaBlend', 'XInputGetAudioDeviceIds', 'XInputGetBatteryInformation')
    },
    @{
        Name             = 'dsound'
        Macro            = 'TML_PROXY_DSOUND'
        RequiredExports  = @('DirectSoundCreate', 'DirectSoundCreate8')
        RequiredOrdinals = @()
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'DirectInput8Create', 'CreateDXGIFactory1', 'XInputGetState', 'AlphaBlend')
    },
    @{
        Name             = 'msimg32'
        Macro            = 'TML_PROXY_MSIMG32'
        RequiredExports  = @('AlphaBlend', 'TransparentBlt', 'GradientFill')
        RequiredOrdinals = @()
        ForbiddenExports = @('GetFileVersionInfoW', 'timeGetTime', 'DirectInput8Create', 'CreateDXGIFactory1', 'XInputGetState', 'DirectSoundCreate8')
    }
)

if ($Proxies -and $Proxies.Count -gt 0) {
    $requested = @($Proxies | ForEach-Object { $_.ToLowerInvariant() })
    $validNames = @($allProxies | ForEach-Object { $_.Name })
    foreach ($r in $requested) {
        if ($validNames -notcontains $r) {
            throw "Unknown proxy target '$r'. Valid targets: $($validNames -join ', ')"
        }
    }
    $targetProxies = @($allProxies | Where-Object { $requested -contains $_.Name })
} else {
    $targetProxies = $allProxies
}
$targetNames = @($targetProxies | ForEach-Object { $_.Name })

Write-Host "=== Step 1: Verifying clean-room workspace & generating per-DLL proxy tables ==="
if (Test-Path -LiteralPath (Join-Path $root 'third_party')) {
    throw "third_party directory must not exist in clean-room build"
}
python (Join-Path $root 'tools\gen_proxy.py')
if ($LASTEXITCODE -ne 0) { throw "gen_proxy.py failed" }

$sharedCppFiles = @(
    'src\logger.cpp',
    'src\memory.cpp',
    'src\assembler.cpp',
    'src\expr.cpp',
    'src\file_redirect.cpp',
    'src\window_helper.cpp',
    'src\ui_engine.cpp',
    'src\ui_backends.cpp',
    'src\ui_model.cpp',
    'src\gui_overlay.cpp',
    'src\mod_manager.cpp'
) | ForEach-Object { "`"$root\$_`"" }
$sharedCppList = $sharedCppFiles -join ' '

function Invoke-ArchBuild([string]$arch, [string]$vcvars, [string]$masmExe, [string]$masmFlags, [string]$linkExtra) {
    Write-Host "=== Step 2 ($arch): Building $($targetProxies.Count) dedicated proxy DLL(s) ==="
    $archObjDir = Join-Path $root "build\$arch"
    $commonObjDir = Join-Path $archObjDir "common"
    $distArchDir = Join-Path $root "dist\$arch"
    New-Item -ItemType Directory -Path $archObjDir -Force | Out-Null
    New-Item -ItemType Directory -Path $commonObjDir -Force | Out-Null
    New-Item -ItemType Directory -Path $distArchDir -Force | Out-Null

    # Clean stale flat *.obj files from legacy universal build layout
    Get-ChildItem -LiteralPath $archObjDir -Filter '*.obj' -File -ErrorAction SilentlyContinue | Remove-Item -Force

    $bridgeAsm = Join-Path $root "src\asm\hook_bridge_$arch.asm"
    $incFlags = "/I`"$root\src`""

    # Compile shared code + hook bridge once per architecture
    $commonCmd = @(
        "`"$vcvars`" >nul",
        "$masmExe /nologo /c $masmFlags /Fo`"$commonObjDir\hook_bridge.obj`" `"$bridgeAsm`"",
        "cl /nologo /std:c++17 /O2 /W4 /WX /EHsc /MT /D_CRT_SECURE_NO_WARNINGS $incFlags /c $sharedCppList /Fo`"$commonObjDir\\`""
    ) -join ' && '

    cmd /c $commonCmd
    if ($LASTEXITCODE -ne 0) { throw "Shared object build failed for $arch" }

    $proxyAsm = Join-Path $root "src\generated\proxy_exports_$arch.asm"
    $proxyCpp = Join-Path $root "src\proxy.cpp"
    $rcFile   = Join-Path $root "src\version_info.rc"

    foreach ($p in $targetProxies) {
        $name = $p.Name
        $macro = $p.Macro
        $dllName = "$name.dll"
        $proxyObjDir = Join-Path $archObjDir $name
        New-Item -ItemType Directory -Path $proxyObjDir -Force | Out-Null

        $defFile = Join-Path $root "src\generated\def\proxy_${name}_$arch.def"
        $outDll = Join-Path $distArchDir $dllName

        $proxyCmd = @(
            "`"$vcvars`" >nul",
            "$masmExe /nologo /c $masmFlags /D$macro=1 /Fo`"$proxyObjDir\proxy_exports.obj`" `"$proxyAsm`"",
            "cl /nologo /std:c++17 /O2 /W4 /WX /EHsc /MT /D_CRT_SECURE_NO_WARNINGS /D$macro=1 $incFlags /c `"$proxyCpp`" /Fo`"$proxyObjDir\proxy.obj`"",
            "rc /nologo /D$macro=1 $incFlags /fo`"$proxyObjDir\version_info.res`" `"$rcFile`"",
            "link /nologo /DLL /OUT:`"$outDll`" /DEF:`"$defFile`" $linkExtra `"$commonObjDir\*.obj`" `"$proxyObjDir\proxy.obj`" `"$proxyObjDir\proxy_exports.obj`" `"$proxyObjDir\version_info.res`" user32.lib gdi32.lib shell32.lib dwmapi.lib"
        ) -join ' && '

        cmd /c $proxyCmd
        if ($LASTEXITCODE -ne 0) { throw "Build failed for $arch/$dllName" }

        # Clean .lib/.exp from dist folder
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $distArchDir "$name.lib"), (Join-Path $distArchDir "$name.exp")

        # Verify exports, strict per-DLL isolation, zero static graphics imports, and version info
        $verifyExpCmd = "`"$vcvars`" >nul && dumpbin /exports `"$outDll`""
        $exportsOut = cmd /c $verifyExpCmd | Out-String
        foreach ($req in $p.RequiredExports) {
            if ($exportsOut -notmatch "\b$req\b") {
                throw "Missing required export '$req' in $outDll"
            }
        }
        foreach ($ord in $p.RequiredOrdinals) {
            if ($exportsOut -notmatch "\b$ord\s+[0-9A-Fa-f]+\s+\[NONAME\]") {
                throw "Missing required ordinal $ord [NONAME] in $outDll"
            }
        }
        if ($p.RequiredOrdinals.Count -eq 0 -and ($exportsOut -match "\[NONAME\]")) {
            throw "Unexpected [NONAME] ordinal export in $outDll"
        }
        if ($exportsOut -match "\bDllMain\b") {
            throw "DllMain must NOT be exported in $outDll"
        }
        if ($exportsOut -match "(?m)^\s*1\s+[0-9A-Fa-f]+\s+\[NONAME\]") {
            throw "Spurious ordinal 1 [NONAME] (from DllMain) must NOT be exported in $outDll"
        }
        foreach ($forb in $p.ForbiddenExports) {
            if ($exportsOut -match "\b$forb\b") {
                throw "Forbidden cross-DLL export '$forb' found in $outDll"
            }
        }

        $verifyImpCmd = "`"$vcvars`" >nul && dumpbin /imports `"$outDll`""
        $importsOut = cmd /c $verifyImpCmd | Out-String
        foreach ($forbidden in @('d3d11\.dll', 'dxgi\.dll', 'd3d9\.dll', 'opengl32\.dll', 'd3dcompiler[^\s]*\.dll')) {
            if ($importsOut -match "(?mi)^\s+$forbidden\s*$") {
                throw "Forbidden static graphics import matching '$forbidden' found in $outDll"
            }
        }

        $verInfo = (Get-Item -LiteralPath $outDll).VersionInfo
        if ($verInfo.OriginalFilename -ne $dllName -or $verInfo.InternalName -ne $dllName) {
            throw "VersionInfo mismatch in $outDll (OriginalFilename='$($verInfo.OriginalFilename)', InternalName='$($verInfo.InternalName)', expected '$dllName')"
        }

        Write-Host "  [OK] $arch/$dllName (OriginalFilename=$($verInfo.OriginalFilename))"
    }
}

Invoke-ArchBuild -arch 'x64' -vcvars $vcvars64 -masmExe 'ml64.exe' -masmFlags '' -linkExtra ''
Invoke-ArchBuild -arch 'x86' -vcvars $vcvars86 -masmExe 'ml.exe' -masmFlags '/coff' -linkExtra '/SAFESEH:NO'

New-Item -ItemType Directory -Path (Join-Path $root 'dist\mods\files') -Force | Out-Null

if (-not $SkipTests) {
    function Run-ArchTest([string]$arch, [string]$vcvars) {
        Write-Host "=== Step 3 ($arch): Building and running test_game.exe ==="
        $testDir = Join-Path $root "tests\run_$arch"
        if (Test-Path -LiteralPath $testDir) {
            Remove-Item -Recurse -Force -LiteralPath $testDir
        }
        New-Item -ItemType Directory -Path (Join-Path $testDir 'mods\files\data') -Force | Out-Null

        $testSrc = Join-Path $root 'tests\test_game.cpp'
        $testExe = Join-Path $testDir 'test_game.exe'
        $cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$testExe`" /Fo`"$testDir\\`""
        cmd /c $cmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $testDir 'test_game.obj'), (Join-Path $testDir 'test_game.lib'), (Join-Path $testDir 'test_game.exp')

        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\version.dll") -Destination (Join-Path $testDir 'version.dll') -Force

        @"
[Loader]
Enabled=1
ModsDir=mods
LooseFilesDir=mods\files
LooseFileOverride=1
LogLevel=2
DebugConsole=0
AutoReloadOnSave=1
InstallCrashLogger=1
TraceFileOpens=0
EnableGui=1
GuiBackend=dx11
ToggleGuiKey=F10
ShowGuiOnStartup=1
"@ | Set-Content -LiteralPath (Join-Path $testDir 'modloader.ini') -Encoding ASCII

        Copy-Item -LiteralPath (Join-Path $root 'tests\test_mods\01_suite.txt') -Destination (Join-Path $testDir 'mods\01_suite.txt') -Force
        Copy-Item -LiteralPath (Join-Path $root "tests\test_mods\02_codecave_$arch.txt") -Destination (Join-Path $testDir 'mods\02_codecave.txt') -Force
        "MODDED_ASSET_OK" | Set-Content -LiteralPath (Join-Path $testDir 'mods\files\data\test_override.txt') -Encoding ASCII -NoNewline

        & $testExe
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log ($arch) ---"
            Get-Content -LiteralPath (Join-Path $testDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $testDir

        # Secondary check (BUG-9): empty mods\files and no [FileRedirect] must NOT install Win32 file hooks
        $noRedirDir = Join-Path $root "tests\run_noredir_$arch"
        if (Test-Path -LiteralPath $noRedirDir) {
            Remove-Item -Recurse -Force -LiteralPath $noRedirDir
        }
        New-Item -ItemType Directory -Path (Join-Path $noRedirDir 'mods\files') -Force | Out-Null
        $cmd2 = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$(Join-Path $noRedirDir 'test_game.exe')`" /Fo`"$noRedirDir\\`""
        cmd /c $cmd2
        if ($LASTEXITCODE -ne 0) { throw "Failed building no-redirect test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $noRedirDir 'test_game.obj'), (Join-Path $noRedirDir 'test_game.lib'), (Join-Path $noRedirDir 'test_game.exp')
        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\version.dll") -Destination (Join-Path $noRedirDir 'version.dll') -Force
        @"
[Loader]
Enabled=1
ModsDir=mods
LooseFilesDir=mods\files
LooseFileOverride=1
LogLevel=2
TraceFileOpens=0
EnableGui=0
"@ | Set-Content -LiteralPath (Join-Path $noRedirDir 'modloader.ini') -Encoding ASCII
        & (Join-Path $noRedirDir 'test_game.exe') --no-redirect-check
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log (no-redirect $arch) ---"
            Get-Content -LiteralPath (Join-Path $noRedirDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe --no-redirect-check failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $noRedirDir
    }

    function Run-ProxySmokeTest([string]$arch, [string]$vcvars, [string]$proxyName, [string]$flag) {
        Write-Host "=== Step 3 ($arch): Running proxy smoke test for $proxyName.dll ==="
        $smokeDir = Join-Path $root "tests\run_smoke_${proxyName}_$arch"
        if (Test-Path -LiteralPath $smokeDir) {
            Remove-Item -Recurse -Force -LiteralPath $smokeDir
        }
        New-Item -ItemType Directory -Path $smokeDir -Force | Out-Null

        $testSrc = Join-Path $root 'tests\test_game.cpp'
        $testExe = Join-Path $smokeDir 'test_game.exe'
        $cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$testExe`" /Fo`"$smokeDir\\`""
        cmd /c $cmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building smoke test_game.exe for $arch/$proxyName" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $smokeDir 'test_game.obj'), (Join-Path $smokeDir 'test_game.lib'), (Join-Path $smokeDir 'test_game.exp')

        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\$proxyName.dll") -Destination (Join-Path $smokeDir "$proxyName.dll") -Force
        @"
[Loader]
Enabled=0
EnableGui=0
LogLevel=1
"@ | Set-Content -LiteralPath (Join-Path $smokeDir 'modloader.ini') -Encoding ASCII

        & $testExe $flag
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log (smoke $proxyName $arch) ---"
            Get-Content -LiteralPath (Join-Path $smokeDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe $flag failed for $arch/$proxyName (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $smokeDir
    }

    function Run-ChainSmokeTest([string]$arch, [string]$vcvars) {
        Write-Host "=== Step 3 ($arch): Running relative ChainDll smoke test for winmm.dll ==="
        $chainDir = Join-Path $root "tests\run_smoke_chain_$arch"
        $subDir = Join-Path $chainDir 'sub'
        if (Test-Path -LiteralPath $chainDir) {
            Remove-Item -Recurse -Force -LiteralPath $chainDir
        }
        New-Item -ItemType Directory -Path $subDir -Force | Out-Null

        $testSrc = Join-Path $root 'tests\test_game.cpp'
        $testExe = Join-Path $chainDir 'test_game.exe'
        $cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$testExe`" /Fo`"$chainDir\\`""
        cmd /c $cmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building chain smoke test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $chainDir 'test_game.obj'), (Join-Path $chainDir 'test_game.lib'), (Join-Path $chainDir 'test_game.exp')

        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\winmm.dll") -Destination (Join-Path $chainDir 'winmm.dll') -Force
        $sysSubDir = if ($arch -eq 'x64') { 'System32' } else { 'SysWOW64' }
        $hostWinmm = Join-Path $env:SystemRoot "$sysSubDir\winmm.dll"
        Copy-Item -LiteralPath $hostWinmm -Destination (Join-Path $subDir 'winmm_chain.dll') -Force

        @"
[Loader]
Enabled=0
EnableGui=0
LogLevel=1
ChainDll=sub\winmm_chain.dll
"@ | Set-Content -LiteralPath (Join-Path $chainDir 'modloader.ini') -Encoding ASCII

        & $testExe --proxy-smoke-chain
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log (chain smoke $arch) ---"
            Get-Content -LiteralPath (Join-Path $chainDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe --proxy-smoke-chain failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $chainDir
    }

    function Run-SteamCompatTest([string]$arch, [string]$vcvars) {
        Write-Host "=== Step 3 ($arch): Running Steam overlay compatibility test (xinput1_3.dll) ==="
        $compatDir = Join-Path $root "tests\run_steam_compat_$arch"
        if (Test-Path -LiteralPath $compatDir) {
            Remove-Item -Recurse -Force -LiteralPath $compatDir
        }
        New-Item -ItemType Directory -Path $compatDir -Force | Out-Null

        $testSrc = Join-Path $root 'tests\test_game.cpp'
        $testExe = Join-Path $compatDir 'test_game.exe'
        $cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$testExe`" /Fo`"$compatDir\\`""
        cmd /c $cmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building steam-overlay-compat test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $compatDir 'test_game.obj'), (Join-Path $compatDir 'test_game.lib'), (Join-Path $compatDir 'test_game.exp')

        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\xinput1_3.dll") -Destination (Join-Path $compatDir 'xinput1_3.dll') -Force
        @"
[Loader]
Enabled=1
LogLevel=2
EnableGui=1
GuiBackend=dx11
ShowGuiOnStartup=1
"@ | Set-Content -LiteralPath (Join-Path $compatDir 'modloader.ini') -Encoding ASCII

        & $testExe --steam-overlay-compat
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log (steam-overlay-compat $arch) ---"
            Get-Content -LiteralPath (Join-Path $compatDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe --steam-overlay-compat failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $compatDir
    }

    function Run-CrashOverflowTest([string]$arch, [string]$vcvars) {
        Write-Host "=== Step 3 ($arch): Running crash-logger stack overflow test (xinput1_3.dll) ==="
        $ovDir = Join-Path $root "tests\run_crash_overflow_$arch"
        if (Test-Path -LiteralPath $ovDir) {
            Remove-Item -Recurse -Force -LiteralPath $ovDir
        }
        New-Item -ItemType Directory -Path $ovDir -Force | Out-Null

        $testSrc = Join-Path $root 'tests\test_game.cpp'
        $testExe = Join-Path $ovDir 'test_game.exe'
        $cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$testExe`" /Fo`"$ovDir\\`""
        cmd /c $cmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building crash-overflow test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $ovDir 'test_game.obj'), (Join-Path $ovDir 'test_game.lib'), (Join-Path $ovDir 'test_game.exp')

        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\xinput1_3.dll") -Destination (Join-Path $ovDir 'xinput1_3.dll') -Force
        @"
[Loader]
Enabled=1
LogLevel=1
EnableGui=0
InstallCrashLogger=1
"@ | Set-Content -LiteralPath (Join-Path $ovDir 'modloader.ini') -Encoding ASCII

        & $testExe --crash-overflow-test
        $ovExit = $LASTEXITCODE
        $ovLogPath = Join-Path $ovDir 'modloader.log'
        $ovLog = Get-Content -LiteralPath $ovLogPath -Raw -ErrorAction SilentlyContinue
        if ($ovExit -eq 0 -or -not $ovLog) {
            throw "crash-overflow-test ($arch) did not crash as expected (exit=$ovExit)"
        }
        $required = @('EXCEPTION_STACK_OVERFLOW', 'Stack: base=', 'Stack scan:')
        if ($arch -eq 'x64') {
            $required += @('Call stack', 'RECURSION:')
        }
        foreach ($needle in $required) {
            if ($ovLog -notmatch [regex]::Escape($needle)) {
                Write-Host "--- modloader.log (crash-overflow $arch) ---"
                Write-Host $ovLog
                throw "crash-overflow-test ($arch) log missing '$needle'"
            }
        }
        Write-Host "  [PASS] Crash overflow test ($arch, exit=$ovExit) logged real stack trace."
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $ovDir
    }

    if ($targetNames -contains 'version') {
        Run-ArchTest -arch 'x64' -vcvars $vcvars64
        Run-ArchTest -arch 'x86' -vcvars $vcvars86
    }
    if ($targetNames -contains 'winmm') {
        Run-ProxySmokeTest -arch 'x64' -vcvars $vcvars64 -proxyName 'winmm' -flag '--proxy-smoke-winmm'
        Run-ProxySmokeTest -arch 'x86' -vcvars $vcvars86 -proxyName 'winmm' -flag '--proxy-smoke-winmm'
        Run-ChainSmokeTest -arch 'x64' -vcvars $vcvars64
        Run-ChainSmokeTest -arch 'x86' -vcvars $vcvars86
    }
    if ($targetNames -contains 'xinput1_3') {
        Run-SteamCompatTest -arch 'x64' -vcvars $vcvars64
        Run-SteamCompatTest -arch 'x86' -vcvars $vcvars86
        Run-CrashOverflowTest -arch 'x64' -vcvars $vcvars64
        Run-CrashOverflowTest -arch 'x86' -vcvars $vcvars86
    }
    if ($targetNames -contains 'xinput1_4') {
        Run-ProxySmokeTest -arch 'x64' -vcvars $vcvars64 -proxyName 'xinput1_4' -flag '--proxy-smoke-xinput'
        Run-ProxySmokeTest -arch 'x86' -vcvars $vcvars86 -proxyName 'xinput1_4' -flag '--proxy-smoke-xinput'
    }
}

Write-Host "=== ALL BUILDS AND TESTS SUCCEEDED ==="
