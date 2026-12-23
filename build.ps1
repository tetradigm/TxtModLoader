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
    'src\fs_utils.cpp',
    'src\ogg_vorbis_decoder.cpp',
    'src\audio_engine.cpp',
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

    # Clean stale flat *.obj files from legacy universal build layout and stale common *.obj files
    Get-ChildItem -LiteralPath $archObjDir -Filter '*.obj' -File -ErrorAction SilentlyContinue | Remove-Item -Force
    Get-ChildItem -LiteralPath $commonObjDir -Filter '*.obj' -File -ErrorAction SilentlyContinue | Remove-Item -Force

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
        foreach ($forbidden in @('d3d11\.dll', 'dxgi\.dll', 'd3d9\.dll', 'opengl32\.dll', 'd3dcompiler[^\s]*\.dll', 'winmm\.dll', 'dsound\.dll', 'mfplat\.dll', 'mfreadwrite\.dll')) {
            if ($importsOut -match "(?mi)^\s+$forbidden\s*$") {
                throw "Forbidden static import matching '$forbidden' found in $outDll"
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
        $audioTestDir = Join-Path $testDir 'mods\audio'
        New-Item -ItemType Directory -Path $audioTestDir -Force | Out-Null
        $audioGenPy = Join-Path $testDir 'gen_audio.py'
        @'
import math, os, struct, sys

out_dir = sys.argv[1]
complex_dir = sys.argv[2]

def write_wav(path, sr, ch, dur_ms, freq):
    n = int(sr * dur_ms / 1000)
    frames = bytearray()
    for i in range(n):
        s = int(max(-1.0, min(1.0, 0.25 * math.sin(2.0 * math.pi * freq * i / sr))) * 32767)
        for _ in range(ch):
            frames += struct.pack('<h', s)
    byte_rate = sr * ch * 2
    block_align = ch * 2
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 36 + len(frames)) + b'WAVE')
        f.write(b'fmt ' + struct.pack('<IHHIIHH', 16, 1, ch, sr, byte_rate, block_align, 16))
        f.write(b'data' + struct.pack('<I', len(frames)) + frames)

def crc8(data):
    c = 0
    for b in data:
        c ^= b
        for _ in range(8):
            c = ((c << 1) ^ 0x07) & 0xFF if (c & 0x80) else ((c << 1) & 0xFF)
    return c

def crc16(data):
    c = 0
    for b in data:
        c ^= (b << 8)
        for _ in range(8):
            c = ((c << 1) ^ 0x8005) & 0xFFFF if (c & 0x8000) else ((c << 1) & 0xFFFF)
    return c

def encode_utf8_num(val):
    if val < 0x80:
        return bytes([val])
    if val < 0x800:
        return bytes([0xC0 | (val >> 6), 0x80 | (val & 0x3F)])
    if val < 0x10000:
        return bytes([0xE0 | (val >> 12), 0x80 | ((val >> 6) & 0x3F), 0x80 | (val & 0x3F)])
    return bytes([0xF0 | (val >> 18), 0x80 | ((val >> 12) & 0x3F), 0x80 | ((val >> 6) & 0x3F), 0x80 | (val & 0x3F)])

def write_flac(path, sr=44100, block_size=1024, num_blocks=4, loop_start=500, loop_len=1500):
    total_samples = block_size * num_blocks
    packed = (sr << 44) | (0 << 41) | (15 << 36) | total_samples
    streaminfo = struct.pack('>HH', block_size, block_size) + b'\x00' * 6 + packed.to_bytes(8, 'big') + b'\x00' * 16
    vendor = b'tmltest'
    comments = [f'LOOPSTART={loop_start}'.encode('ascii'), f'LOOPLENGTH={loop_len}'.encode('ascii')]
    vc = struct.pack('<I', len(vendor)) + vendor + struct.pack('<I', len(comments))
    for c in comments:
        vc += struct.pack('<I', len(c)) + c
    out = bytearray(b'fLaC')
    out += bytes([0x00]) + len(streaminfo).to_bytes(3, 'big') + streaminfo
    out += bytes([0x84]) + len(vc).to_bytes(3, 'big') + vc
    for idx in range(num_blocks):
        hdr = bytearray([0xFF, 0xF8, 0x79, 0x08])
        hdr += encode_utf8_num(idx)
        hdr += struct.pack('>H', block_size - 1)
        hdr.append(crc8(hdr))
        frame = bytearray(hdr)
        frame.append(0x00)
        sample_val = 2000 if (idx % 2 == 0) else -2000
        frame += struct.pack('>h', sample_val)
        frame += struct.pack('>H', crc16(frame))
        out += frame
    with open(path, 'wb') as f:
        f.write(out)

write_wav(os.path.join(out_dir, '01_alpha.wav'), 44100, 2, 150, 440.0)
write_flac(os.path.join(out_dir, '02_Beta.flac'), 44100, 1024, 4, 500, 1500)
write_wav(os.path.join(out_dir, '03_gamma.WAV'), 22050, 1, 120, 660.0)

def ogg_crc32(data):
    crc = 0
    for b in data:
        crc ^= (b << 24)
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if (crc & 0x80000000) else ((crc << 1) & 0xFFFFFFFF)
    return crc

def make_ogg_page(serial, seq, header_type, granule, packets):
    segs = bytearray()
    body = bytearray()
    for p in packets:
        rem = len(p)
        while rem >= 255:
            segs.append(255)
            rem -= 255
        segs.append(rem)
        body += p
    hdr = bytearray(b'OggS')
    hdr.append(0) # version
    hdr.append(header_type)
    hdr += struct.pack('<qIII', granule, serial, seq, 0)
    hdr.append(len(segs))
    page = bytearray(hdr + segs + body)
    crc = ogg_crc32(page)
    struct.pack_into('<I', page, 22, crc)
    return bytes(page)

class BitWriter:
    def __init__(self):
        self.buf = bytearray()
        self.cur = 0
        self.nbits = 0
    def write(self, val, bits):
        for i in range(bits):
            if (val >> i) & 1:
                self.cur |= (1 << self.nbits)
            self.nbits += 1
            if self.nbits == 8:
                self.buf.append(self.cur)
                self.cur = 0
                self.nbits = 0
    def write_bytes(self, b):
        for x in b:
            self.write(x, 8)
    def finish(self):
        if self.nbits > 0:
            self.buf.append(self.cur)
            self.cur = 0
            self.nbits = 0
        return bytes(self.buf)

def vorbis_float32_pack(val):
    if val == 0.0:
        return 0
    sign = 0x80000000 if val < 0.0 else 0
    m, e = math.frexp(abs(val))
    mant = int(round(m * (1 << 21)))
    exp = e + 767
    if mant >= (1 << 21):
        mant >>= 1
        exp += 1
    return sign | ((exp & 0x3FF) << 21) | (mant & 0x1FFFFF)

def write_ogg_vorbis(path):
    serial = 0x12345678
    # Packet 1: Identification header (stereo 44100 Hz, bs0=256 (exp 8), bs1=2048 (exp 11))
    id_bw = BitWriter()
    id_bw.write(1, 8)
    id_bw.write_bytes(b'vorbis')
    id_bw.write(0, 32)       # version
    id_bw.write(2, 8)        # channels
    id_bw.write(44100, 32)   # sample rate
    id_bw.write(0, 32)       # bitrate max
    id_bw.write(128000, 32)  # bitrate nominal
    id_bw.write(0, 32)       # bitrate min
    id_bw.write(8, 4)        # bs0 = 256
    id_bw.write(11, 4)       # bs1 = 2048
    id_bw.write(1, 1)        # framing
    pkt_id = id_bw.finish()

    # Packet 2: Comment header with LOOPSTART=256 and LOOPLENGTH=1024
    cm_bw = BitWriter()
    cm_bw.write(3, 8)
    cm_bw.write_bytes(b'vorbis')
    vendor = b'tml_ogg_test'
    cm_bw.write(len(vendor), 32)
    cm_bw.write_bytes(vendor)
    comments = [b'LOOPSTART=256', b'LOOPLENGTH=1024']
    cm_bw.write(len(comments), 32)
    for c in comments:
        cm_bw.write(len(c), 32)
        cm_bw.write_bytes(c)
    cm_bw.write(1, 1)
    pkt_cm = cm_bw.finish()

    # Packet 3: Setup header
    st_bw = BitWriter()
    st_bw.write(5, 8)
    st_bw.write_bytes(b'vorbis')
    st_bw.write(2, 8) # 3 codebooks (count - 1)

    # Codebook 0: scalar/floor book (dims=1, entries=4, unordered dense, lengths [1,2,3,3], lookup=0)
    st_bw.write(0x564342, 24)
    st_bw.write(1, 16)
    st_bw.write(4, 24)
    st_bw.write(0, 1) # unordered
    st_bw.write(0, 1) # dense
    for l in (1, 2, 3, 3):
        st_bw.write(l - 1, 5)
    st_bw.write(0, 4) # lookup_type = 0

    # Codebook 1: residue classbook (single-entry len=1, dims=2, entries=1, lookup=0)
    st_bw.write(0x564342, 24)
    st_bw.write(2, 16)
    st_bw.write(1, 24)
    st_bw.write(0, 1) # unordered
    st_bw.write(0, 1) # dense
    st_bw.write(0, 5) # length = 1
    st_bw.write(0, 4) # lookup_type = 0

    # Codebook 2: residue VQ book (dims=4, entries=2, lengths=[1,1], lookup=2 explicit)
    st_bw.write(0x564342, 24)
    st_bw.write(4, 16)
    st_bw.write(2, 24)
    st_bw.write(0, 1) # unordered
    st_bw.write(0, 1) # dense
    st_bw.write(0, 5) # length = 1 (sym 0 -> bit 0)
    st_bw.write(0, 5) # length = 1 (sym 1 -> bit 1)
    st_bw.write(2, 4) # lookup_type = 2
    st_bw.write(vorbis_float32_pack(-10.0), 32) # min
    st_bw.write(vorbis_float32_pack(2.0), 32)   # delta
    st_bw.write(7, 4) # value_bits = 8 (7 + 1)
    st_bw.write(0, 1) # sequence_p = 0
    # sym 0 -> +10 (mult=10), sym 1 -> -10 (mult=0)
    for m in (10, 10, 10, 10, 0, 0, 0, 0):
        st_bw.write(m, 8)

    # Time domain transforms: 1 entry, value 0
    st_bw.write(0, 6)
    st_bw.write(0, 16)

    # Floors: 1 entry, type 1, partitions=0, multiplier=1, rangebits=8
    st_bw.write(0, 6)
    st_bw.write(1, 16)
    st_bw.write(0, 5) # partitions = 0
    st_bw.write(0, 2) # multiplier = 1
    st_bw.write(8, 4) # rangebits = 8

    # Residues: 1 entry, type 2, begin=0, end=128, partitionSize=32, classes=1, classbook=1
    st_bw.write(0, 6)
    st_bw.write(2, 16)
    st_bw.write(0, 24)
    st_bw.write(128, 24)
    st_bw.write(31, 24) # partitionSize = 32
    st_bw.write(0, 6)   # classifications = 1
    st_bw.write(1, 8)   # classbook = 1
    st_bw.write(1, 3)   # cascade[0] low = 1 (pass 0 active)
    st_bw.write(0, 1)   # cascade[0] hi flag = 0
    st_bw.write(2, 8)   # books[0][0] = 2

    # Mappings: 1 entry, type 0, submaps=1, coupling=1 (mag=0, ang=1), floor=0, res=0
    st_bw.write(0, 6)
    st_bw.write(0, 16)
    st_bw.write(0, 1) # submaps_flag = 0 (submaps = 1)
    st_bw.write(1, 1) # coupling_flag = 1
    st_bw.write(0, 8) # coupling_steps = 1
    st_bw.write(0, 1) # mag = 0
    st_bw.write(1, 1) # ang = 1
    st_bw.write(0, 2) # reserved
    st_bw.write(0, 8) # reserved time
    st_bw.write(0, 8) # floor = 0
    st_bw.write(0, 8) # residue = 0

    # Modes: 2 entries (mode 0 short, mode 1 long)
    st_bw.write(1, 6)
    st_bw.write(0, 1); st_bw.write(0, 16); st_bw.write(0, 16); st_bw.write(0, 8)
    st_bw.write(1, 1); st_bw.write(0, 16); st_bw.write(0, 16); st_bw.write(0, 8)
    st_bw.write(1, 1) # framing
    pkt_st = st_bw.finish()

    def make_audio_pkt(flip):
        bw = BitWriter()
        bw.write(0, 1)   # audio packet type = 0
        bw.write(1, 1)   # mode 1 (long bs1=2048)
        bw.write(1, 1)   # prev_window_flag
        bw.write(1, 1)   # next_window_flag
        # Floor ch 0
        bw.write(1, 1); bw.write(220, 8); bw.write(220, 8)
        # Floor ch 1
        bw.write(1, 1); bw.write(210, 8); bw.write(210, 8)
        # Residue type 2: 4 partitions of size 32, partWords=2 -> 2 classbook calls, 8 VQ syms per partition
        for g in range(2):
            bw.write(0, 1) # classbook sym 0
            for p in range(2):
                for s in range(8):
                    bw.write(((s + p + g + flip) & 1), 1)
        return bw.finish()

    audio_pkts = [make_audio_pkt(i) for i in range(6)]
    data = bytearray()
    data += make_ogg_page(serial, 0, 0x02, 0, [pkt_id])
    data += make_ogg_page(serial, 1, 0x00, 0, [pkt_cm, pkt_st])
    data += make_ogg_page(serial, 2, 0x00, 2048, audio_pkts[:3])
    data += make_ogg_page(serial, 3, 0x04, 5120, audio_pkts[3:])
    with open(path, 'wb') as f:
        f.write(data)

def ilog(x):
    r = 0
    while x > 0:
        r += 1
        x >>= 1
    return r

def assign_vorbis_codes(lengths):
    marker = [0] * 33
    codes = {}
    for sym, length in enumerate(lengths):
        if length == 0:
            continue
        entry = marker[length]
        assert entry < (1 << length), f'oversubscribed at sym={sym} len={length}'
        for d in range(length, 0, -1):
            if marker[d] & 1:
                marker[d] = (marker[1] + 1) if d == 1 else (marker[d - 1] << 1)
                break
            marker[d] += 1
        old_prev = entry
        for d in range(length + 1, 33):
            if (marker[d] >> 1) == old_prev:
                old_prev = marker[d]
                marker[d] = marker[d - 1] << 1
            else:
                break
        lsb = 0
        for b in range(length):
            if (entry >> (length - 1 - b)) & 1:
                lsb |= (1 << b)
        codes[sym] = (lsb, length)
    used = [l for l in lengths if l > 0]
    if not (len(used) == 1 and used[0] == 1):
        for d in range(1, 33):
            assert marker[d] == (1 << d), f'undersubscribed at depth={d}'
    return codes

def make_raw_ogg_page(serial, seq, header_type, granule, segs, body):
    hdr = bytearray(b'OggS')
    hdr.append(0)
    hdr.append(header_type)
    hdr += struct.pack('<qIII', granule, serial, seq, 0)
    hdr.append(len(segs))
    page = bytearray(hdr + bytes(segs) + bytes(body))
    crc = ogg_crc32(page)
    struct.pack_into('<I', page, 22, crc)
    return bytes(page)

def emit_multipage_packet(serial, start_seq, pkt, chunk_segs=6):
    # Split a single large packet into multiple Ogg pages (each page holds chunk_segs * 255 bytes until final).
    pages = bytearray()
    pos = 0
    seq = start_seq
    first = True
    while True:
        chunk_bytes = chunk_segs * 255
        if len(pkt) - pos > chunk_bytes:
            segs = [255] * chunk_segs
            body = pkt[pos:pos + chunk_bytes]
            ht = 0x00 if first else 0x01
            pages += make_raw_ogg_page(serial, seq, ht, -1, segs, body)
            pos += chunk_bytes
            seq += 1
            first = False
        else:
            rem = len(pkt) - pos
            segs = []
            r = rem
            while r >= 255:
                segs.append(255)
                r -= 255
            segs.append(r)
            ht = 0x00 if first else 0x01
            pages += make_raw_ogg_page(serial, seq, ht, 0, segs, pkt[pos:])
            seq += 1
            break
    return bytes(pages), seq

def write_complex_ogg_vorbis(path):
    serial = 0x2468ACE0
    # Packet 1: Identification header (stereo 48000 Hz, bs0=256, bs1=2048)
    id_bw = BitWriter()
    id_bw.write(1, 8)
    id_bw.write_bytes(b'vorbis')
    id_bw.write(0, 32)
    id_bw.write(2, 8)
    id_bw.write(48000, 32)
    id_bw.write(0, 32)
    id_bw.write(160000, 32)
    id_bw.write(0, 32)
    id_bw.write(8, 4)
    id_bw.write(11, 4)
    id_bw.write(1, 1)
    pkt_id = id_bw.finish()

    # Packet 2: Large Comment header (> 5 KB) with LOOPSTART/LOOPEND + trailing zero padding after framing byte
    vendor = b'tml_complex_ogg'
    comments = [b'LOOPSTART=512', b'LOOPEND=4096', b'PAD=' + (b'A' * 5200)]
    pkt_cm = bytearray()
    pkt_cm += b'\x03vorbis'
    pkt_cm += struct.pack('<I', len(vendor)) + vendor
    pkt_cm += struct.pack('<I', len(comments))
    for c in comments:
        pkt_cm += struct.pack('<I', len(c)) + c
    pkt_cm += b'\x01\x00\x00' # framing byte + trailing zero padding
    pkt_cm = bytes(pkt_cm)

    cb0_lens = [4, 3, 2, 2, 4, 3, 4, 4]             # unordered dense non-monotonic
    cb1_lens = [0, 4, 0, 2, 0, 3, 4, 2, 3, 3]       # unordered sparse non-monotonic
    cb2_lens = [2, 2, 2, 2]                         # classbook (dims=2, 4 entries)
    cb3_lens = [2, 2, 2, 2]                         # ordered lattice VQ (lookup=1, sequence_p=1)
    cb4_lens = [1, 1]                               # explicit VQ (lookup=2)
    cb5_lens = [1, 1]                               # Floor 1 class 1 subclass book 0

    cb0_codes = assign_vorbis_codes(cb0_lens)
    cb1_codes = assign_vorbis_codes(cb1_lens)
    cb2_codes = assign_vorbis_codes(cb2_lens)
    cb3_codes = assign_vorbis_codes(cb3_lens)
    cb4_codes = assign_vorbis_codes(cb4_lens)
    cb5_codes = assign_vorbis_codes(cb5_lens)

    st_bw = BitWriter()
    st_bw.write(5, 8)
    st_bw.write_bytes(b'vorbis')
    st_bw.write(5, 8) # 6 codebooks (count - 1)

    # Codebook 0: unordered dense, non-monotonic
    st_bw.write(0x564342, 24); st_bw.write(1, 16); st_bw.write(len(cb0_lens), 24)
    st_bw.write(0, 1); st_bw.write(0, 1)
    for l in cb0_lens:
        st_bw.write(l - 1, 5)
    st_bw.write(0, 4)

    # Codebook 1: unordered sparse, non-monotonic
    st_bw.write(0x564342, 24); st_bw.write(1, 16); st_bw.write(len(cb1_lens), 24)
    st_bw.write(0, 1); st_bw.write(1, 1) # sparse
    for l in cb1_lens:
        if l > 0:
            st_bw.write(1, 1); st_bw.write(l - 1, 5)
        else:
            st_bw.write(0, 1)
    st_bw.write(0, 4)

    # Codebook 2: residue classbook (dims=2, entries=4, unordered dense)
    st_bw.write(0x564342, 24); st_bw.write(2, 16); st_bw.write(len(cb2_lens), 24)
    st_bw.write(0, 1); st_bw.write(0, 1)
    for l in cb2_lens:
        st_bw.write(l - 1, 5)
    st_bw.write(0, 4)

    # Codebook 3: ordered lattice VQ (dims=2, entries=4, lookup=1, sequence_p=1)
    st_bw.write(0x564342, 24); st_bw.write(2, 16); st_bw.write(len(cb3_lens), 24)
    st_bw.write(1, 1) # ordered
    st_bw.write(2 - 1, 5) # curLen = 2
    st_bw.write(4, ilog(4)) # num = 4
    st_bw.write(1, 4) # lookup_type = 1
    st_bw.write(vorbis_float32_pack(-4.0), 32)
    st_bw.write(vorbis_float32_pack(8.0), 32)
    st_bw.write(3, 4) # value_bits = 4 (3 + 1)
    st_bw.write(1, 1) # sequence_p = 1
    st_bw.write(0, 4); st_bw.write(1, 4) # lookup_values = 2

    # Codebook 4: explicit VQ (dims=4, entries=2, lookup=2)
    st_bw.write(0x564342, 24); st_bw.write(4, 16); st_bw.write(len(cb4_lens), 24)
    st_bw.write(0, 1); st_bw.write(0, 1)
    for l in cb4_lens:
        st_bw.write(l - 1, 5)
    st_bw.write(2, 4) # lookup_type = 2
    st_bw.write(vorbis_float32_pack(-2.0), 32)
    st_bw.write(vorbis_float32_pack(4.0), 32)
    st_bw.write(1, 4) # value_bits = 2 (1 + 1)
    st_bw.write(0, 1) # sequence_p = 0
    for m in (1, 0, 1, 0, 0, 1, 0, 1):
        st_bw.write(m, 2)

    # Codebook 5: Floor 1 class 1 subclass book 0
    st_bw.write(0x564342, 24); st_bw.write(1, 16); st_bw.write(len(cb5_lens), 24)
    st_bw.write(0, 1); st_bw.write(0, 1)
    for l in cb5_lens:
        st_bw.write(l - 1, 5)
    st_bw.write(0, 4)

    # Time domain transforms: 1 entry, value 0
    st_bw.write(0, 6); st_bw.write(0, 16)

    # Floor 1: partitions=2, partClass=[0, 1]
    st_bw.write(0, 6) # floor count - 1
    st_bw.write(1, 16) # type 1
    st_bw.write(2, 5) # partitions = 2
    st_bw.write(0, 4); st_bw.write(1, 4) # classes 0, 1
    # Class 0: dims=2, subclasses=0, subbook[0]=0
    st_bw.write(1, 3); st_bw.write(0, 2); st_bw.write(1, 8)
    # Class 1: dims=1, subclasses=1, masterbook=1, subbook[0]=5, subbook[1]=-1
    st_bw.write(0, 3); st_bw.write(1, 2); st_bw.write(1, 8); st_bw.write(6, 8); st_bw.write(0, 8)
    st_bw.write(0, 2) # multiplier = 1
    st_bw.write(8, 4) # rangebits = 8
    # Unsorted X post positions (vals = 2 + 2 + 1 = 5): [0, 256, 32, 128, 64]
    st_bw.write(32, 8); st_bw.write(128, 8); st_bw.write(64, 8)

    # Residue type 2: 2 classes, multi-pass (class 0 -> passes 0 & 1, class 1 -> pass 0)
    st_bw.write(0, 6)
    st_bw.write(2, 16)
    st_bw.write(0, 24)
    st_bw.write(128, 24)
    st_bw.write(31, 24) # partitionSize = 32
    st_bw.write(1, 6)   # classifications = 2 (count - 1)
    st_bw.write(2, 8)   # classbook = 2 (dims=2)
    st_bw.write(3, 3); st_bw.write(0, 1) # cascade[0] = 0b011 (passes 0, 1)
    st_bw.write(1, 3); st_bw.write(0, 1) # cascade[1] = 0b001 (pass 0)
    st_bw.write(3, 8); st_bw.write(4, 8) # books[0][0]=3, books[0][1]=4
    st_bw.write(3, 8)                    # books[1][0]=3

    # Mapping: 1 entry, type 0, submaps=1, coupling=1 (mag=0, ang=1)
    st_bw.write(0, 6); st_bw.write(0, 16)
    st_bw.write(0, 1); st_bw.write(1, 1); st_bw.write(0, 8)
    st_bw.write(0, 1); st_bw.write(1, 1); st_bw.write(0, 2)
    st_bw.write(0, 8); st_bw.write(0, 8); st_bw.write(0, 8)

    # Modes: 2 entries (mode 0 short, mode 1 long)
    st_bw.write(1, 6)
    st_bw.write(0, 1); st_bw.write(0, 16); st_bw.write(0, 16); st_bw.write(0, 8)
    st_bw.write(1, 1); st_bw.write(0, 16); st_bw.write(0, 16); st_bw.write(0, 8)
    st_bw.write(1, 1) # framing
    pkt_st = st_bw.finish()

    def write_sym(bw, codes, sym):
        lsb, length = codes[sym]
        bw.write(lsb, length)

    def make_complex_pkt(mode_idx, prev_flag, next_flag, flip):
        bw = BitWriter()
        bw.write(0, 1)
        bw.write(mode_idx, 1)
        if mode_idx == 1:
            bw.write(prev_flag, 1)
            bw.write(next_flag, 1)
        for ch in range(2):
            bw.write(1, 1) # nonzero
            base_y = 215 if ch == 0 else 205
            bw.write(base_y, 8); bw.write(base_y, 8)
            # Class 0 (dims=2, cb0): symbols 0, 4 (mix of len 4)
            write_sym(bw, cb0_codes, 0 if (flip + ch) & 1 else 2)
            write_sym(bw, cb0_codes, 3 if (flip + ch) & 1 else 5)
            # Class 1 (dims=1, subclasses=1, masterbook=cb1): alternate subclass 0 (cb5) and subclass 1 (unused -1)
            mb_sym = 1 if (flip + ch) & 1 else 6 # 1&1=1 (unused -1), 6&1=0 (cb5)
            write_sym(bw, cb1_codes, mb_sym)
            if (mb_sym & 1) == 0:
                write_sym(bw, cb5_codes, flip & 1)
        # Residue type 2: 4 partitions (partWords=2 -> 2 classbook syms)
        # Use class pairs (0, 1) -> sym 1 and (1, 0) -> sym 2
        cls_pair = [1, 2] if (flip & 1) == 0 else [2, 1]
        classes = []
        for g in range(2):
            sym = cls_pair[g]
            write_sym(bw, cb2_codes, sym)
            c0 = sym // 2
            c1 = sym % 2
            classes.append(c0)
            classes.append(c1)
        # Pass 0: all 4 partitions use book 3 (dims=2 -> 16 syms per partition)
        for p in range(4):
            for s in range(16):
                write_sym(bw, cb3_codes, (s + p + flip) & 3)
        # Pass 1: only class 0 partitions use book 4 (dims=4 -> 8 syms per partition)
        for p in range(4):
            if classes[p] == 0:
                for s in range(8):
                    write_sym(bw, cb4_codes, (s + p + flip) & 1)
        return bw.finish()

    # S -> L -> L -> S -> L -> L -> L (total decoded frames = 4800)
    plan = [(0, 0, 0), (1, 0, 1), (1, 1, 0), (0, 0, 0), (1, 0, 1), (1, 1, 1), (1, 1, 1)]
    audio_pkts = [make_complex_pkt(m, pf, nf, i) for i, (m, pf, nf) in enumerate(plan)]

    data = bytearray()
    seq = 0
    data += make_ogg_page(serial, seq, 0x02, 0, [pkt_id]); seq += 1
    cm_pages, seq = emit_multipage_packet(serial, seq, pkt_cm, chunk_segs=6)
    data += cm_pages
    data += make_ogg_page(serial, seq, 0x00, 0, [pkt_st]); seq += 1
    data += make_ogg_page(serial, seq, 0x00, 1600, audio_pkts[:3]); seq += 1
    data += make_ogg_page(serial, seq, 0x04, 4800, audio_pkts[3:]); seq += 1
    with open(path, 'wb') as f:
        f.write(data)

write_ogg_vorbis(os.path.join(out_dir, '04_delta.ogg'))
write_complex_ogg_vorbis(os.path.join(complex_dir, '05_complex.ogg'))
with open(os.path.join(out_dir, 'readme.txt'), 'wb') as f:
    f.write(b'not an audio file')
'@ | Set-Content -LiteralPath $audioGenPy -Encoding ASCII
        python $audioGenPy "$audioTestDir" "$testDir"
        if ($LASTEXITCODE -ne 0) { throw "Failed generating test audio fixtures for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue $audioGenPy

        # Standalone clean-room Ogg Vorbis I unit test (IMDCT math + decode + loop tags + seek)
        $oggTestSrc = Join-Path $testDir 'ogg_unit_test.cpp'
        $oggTestExe = Join-Path $testDir 'ogg_unit_test.exe'
        @'
#include "ogg_vorbis_decoder.h"
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static bool CheckOggFixture(
    const wchar_t* path,
    uint32_t expectedRate,
    uint32_t expectedCh,
    bool expectLengthTag,
    uint64_t expectedStart,
    uint64_t expectedSecondTag,
    uint64_t seekTarget) {
    std::string err;
    auto s = tml::ogg::OggVorbisStream::Open(path, &err);
    if (!s) {
        std::fprintf(stderr, "[FAIL] Failed opening %ls: %s\n", path, err.c_str());
        return false;
    }
    if (s->SampleRate() != expectedRate || s->Channels() != expectedCh || s->TotalNativeFrames() == 0) {
        std::fprintf(stderr, "[FAIL] Unexpected Ogg metadata for %ls: sr=%u ch=%u total=%llu\n",
                     path, s->SampleRate(), s->Channels(), static_cast<unsigned long long>(s->TotalNativeFrames()));
        return false;
    }
    const auto& lt = s->GetLoopTags();
    if (!lt.hasStart || lt.startFrame != expectedStart) {
        std::fprintf(stderr, "[FAIL] Unexpected LOOPSTART tag for %ls\n", path);
        return false;
    }
    if (expectLengthTag) {
        if (!lt.hasLength || lt.lengthFrames != expectedSecondTag) {
            std::fprintf(stderr, "[FAIL] Unexpected LOOPLENGTH tag for %ls\n", path);
            return false;
        }
    } else {
        if (!lt.hasEnd || lt.endFrame != expectedSecondTag) {
            std::fprintf(stderr, "[FAIL] Unexpected LOOPEND tag for %ls\n", path);
            return false;
        }
    }
    std::vector<float> buf(512 * 2, 0.0f);
    size_t totalRead = 0;
    float maxAbs = 0.0f;
    while (true) {
        size_t got = s->ReadStereoFloat(buf.data(), 512);
        if (got == 0) break;
        for (size_t i = 0; i < got * 2; ++i) {
            if (!std::isfinite(buf[i])) {
                std::fprintf(stderr, "[FAIL] Non-finite sample in Ogg decode (%ls)\n", path);
                return false;
            }
            float a = std::fabs(buf[i]);
            if (a > maxAbs) maxAbs = a;
        }
        totalRead += got;
    }
    if (totalRead == 0 || maxAbs <= 0.01f) {
        std::fprintf(stderr, "[FAIL] Ogg decode produced silent/empty output (%ls, frames=%zu maxAbs=%f)\n",
                     path, totalRead, maxAbs);
        return false;
    }
    if (!s->SeekToNativeFrame(seekTarget)) {
        std::fprintf(stderr, "[FAIL] Ogg SeekToNativeFrame(%llu) failed (%ls)\n",
                     static_cast<unsigned long long>(seekTarget), path);
        return false;
    }
    size_t postGot = s->ReadStereoFloat(buf.data(), 256);
    float postMax = 0.0f;
    for (size_t i = 0; i < postGot * 2; ++i) {
        if (!std::isfinite(buf[i])) {
            std::fprintf(stderr, "[FAIL] Non-finite sample after Ogg seek (%ls)\n", path);
            return false;
        }
        float a = std::fabs(buf[i]);
        if (a > postMax) postMax = a;
    }
    if (postGot == 0 || postMax <= 0.01f) {
        std::fprintf(stderr, "[FAIL] Ogg post-seek decode silent/empty (%ls, frames=%zu maxAbs=%f)\n",
                     path, postGot, postMax);
        return false;
    }
    std::printf("[PASS] Clean-room Ogg Vorbis I unit test succeeded (%ls, frames=%zu, maxAbs=%.4f, postMax=%.4f)\n",
                path, totalRead, maxAbs, postMax);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return 2;
    if (!tml::ogg::OggVorbisStream::SelfTestImdct()) {
        std::fprintf(stderr, "[FAIL] OggVorbisStream::SelfTestImdct failed\n");
        return 1;
    }
    if (!CheckOggFixture(argv[1], 44100, 2, true, 256, 1024, 256)) return 1;
    if (!CheckOggFixture(argv[2], 48000, 2, false, 512, 4096, 512)) return 1;
    return 0;
}
'@ | Set-Content -LiteralPath $oggTestSrc -Encoding ASCII
        $oggDecCpp = Join-Path $root 'src\ogg_vorbis_decoder.cpp'
        $oggInc = Join-Path $root 'src'
        $oggCmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /WX /EHsc /MT /I`"$oggInc`" `"$oggTestSrc`" `"$oggDecCpp`" /Fe:`"$oggTestExe`" /Fo`"$testDir\\`""
        cmd /c $oggCmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building ogg_unit_test.exe for $arch" }
        $complexOgg = Join-Path $testDir '05_complex.ogg'
        & $oggTestExe (Join-Path $audioTestDir '04_delta.ogg') $complexOgg
        if ($LASTEXITCODE -ne 0) { throw "ogg_unit_test.exe failed for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue $oggTestSrc, $oggTestExe, $complexOgg, (Join-Path $testDir 'ogg_unit_test.obj'), (Join-Path $testDir 'ogg_vorbis_decoder.obj')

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
        Copy-Item -LiteralPath (Join-Path $root 'tests\test_mods\03_wait_module.txt') -Destination (Join-Path $testDir 'mods\03_wait_module.txt') -Force
        Copy-Item -LiteralPath (Join-Path $root 'tests\test_mods\04_validation_errors.txt') -Destination (Join-Path $testDir 'mods\04_validation_errors.txt') -Force
        "MODDED_ASSET_OK" | Set-Content -LiteralPath (Join-Path $testDir 'mods\files\data\test_override.txt') -Encoding ASCII -NoNewline

        # Build late-loaded test module DLL for Issue 4 deferred hook/patch tests
        $lateSrc = Join-Path $root 'tests\late_mod_test.cpp'
        $lateDll = Join-Path $testDir 'late_mod_test.dll'
        $lateCmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /MT /LD `"$lateSrc`" /Fe:`"$lateDll`" /Fo`"$testDir\\`""
        cmd /c $lateCmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building late_mod_test.dll for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $testDir 'late_mod_test.obj'), (Join-Path $testDir 'late_mod_test.lib'), (Join-Path $testDir 'late_mod_test.exp')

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

        # Secondary check (Bug 2): non-matching TargetExe must NOT open/rotate modloader.log or install crash handler
        $targetSkipDir = Join-Path $root "tests\run_targetexe_$arch"
        if (Test-Path -LiteralPath $targetSkipDir) {
            Remove-Item -Recurse -Force -LiteralPath $targetSkipDir
        }
        New-Item -ItemType Directory -Path $targetSkipDir -Force | Out-Null
        $cmd3 = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$(Join-Path $targetSkipDir 'test_game.exe')`" /Fo`"$targetSkipDir\\`""
        cmd /c $cmd3
        if ($LASTEXITCODE -ne 0) { throw "Failed building targetexe-skip test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $targetSkipDir 'test_game.obj'), (Join-Path $targetSkipDir 'test_game.lib'), (Join-Path $targetSkipDir 'test_game.exp')
        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\version.dll") -Destination (Join-Path $targetSkipDir 'version.dll') -Force
        @"
[Loader]
Enabled=1
TargetExe=NonMatchingGame.exe
InstallCrashLogger=1
LogLevel=2
EnableGui=0
"@ | Set-Content -LiteralPath (Join-Path $targetSkipDir 'modloader.ini') -Encoding ASCII
        "SENTINEL_LOG_DO_NOT_ROTATE" | Set-Content -LiteralPath (Join-Path $targetSkipDir 'modloader.log') -Encoding ASCII -NoNewline
        & (Join-Path $targetSkipDir 'test_game.exe') --target-exe-skip-check
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log (targetexe-skip $arch) ---"
            Get-Content -LiteralPath (Join-Path $targetSkipDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe --target-exe-skip-check failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $targetSkipDir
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
