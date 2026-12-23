#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "user32.lib")

namespace {

struct PlayerData {
    uint32_t shield;
    float speed;
    char name[32];
};

PlayerData g_player = { 10, 1.0f, "Hero" };
volatile uint32_t g_helperCalls = 0;
volatile uint32_t g_traceCounter = 0;
volatile int32_t g_trophyZero = 0;
volatile float g_floatZero = 0.0f;

// Dedicated executable section with deterministic machine code for AOB + Patch + Codecave tests.
#pragma section(".tcode", execute, read)

#if defined(_WIN64)
// 1) Stub_GetItemCap: mov eax, 20; ret  (B8 14 00 00 00 C3)
__declspec(allocate(".tcode")) uint8_t Stub_GetItemCap[16] = {
    0xB8, 0x14, 0x00, 0x00, 0x00, // mov eax, 20
    0xC3                          // ret
};

// 2) Stub_ClampStat(int32_t val in ECX): mov eax, ecx; nop*10; ret
// Marker pattern: 89 C8 90 90 90 90 90 90 90 90 C3
__declspec(allocate(".tcode")) uint8_t Stub_ClampStat[32] = {
    0x89, 0xC8,                   // mov eax, ecx
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90,
    0xC3                          // ret
};

// 3) Stub_CallMoveSite(void* hero in RCX, float* vel in RDX, float* outDelta in R8):
//    sub rsp, 28h; call <CalcDelta>; add rsp, 28h; ret
// Marker: 48 83 EC 28 E8 00 00 00 00 48 83 C4 28 C3
__declspec(allocate(".tcode")) uint8_t Stub_CallMoveSite[32] = {
    0x48, 0x83, 0xEC, 0x28,       // sub rsp, 28h
    0xE8, 0x00, 0x00, 0x00, 0x00, // call rel32 (patched by InitCodeStubs at startup before loader wait_anchor!)
    0x48, 0x83, 0xC4, 0x28,       // add rsp, 28h
    0xC3                          // ret
};

// 4) Stub_AnchorWait: 44 0F B7 D2 4C 8B C9 C3
__declspec(allocate(".tcode")) uint8_t Stub_AnchorWait[16] = {
    0x44, 0x0F, 0xB7, 0xD2,
    0x4C, 0x8B, 0xC9,
    0xC3
};

// 5) Stub_EmitStolenTest(int32_t takeBranch):
//    test ecx, ecx; je +7 (to 0x0B); mov eax, [rip + 8] (to 0x12); ret; mov eax, 0x55555555; ret; nop; dd 0x12345678
__declspec(allocate(".tcode")) uint8_t Stub_EmitStolenTest[32] = {
    0x85, 0xC9,                         // test ecx, ecx
    0x74, 0x07,                         // je +7 -> offset 0x0B
    0x8B, 0x05, 0x08, 0x00, 0x00, 0x00, // mov eax, [rip + 8] -> offset 0x12
    0xC3,                               // ret
    0xB8, 0x55, 0x55, 0x55, 0x55,       // mov eax, 0x55555555
    0xC3,                               // ret
    0x90,                               // pad
    0x78, 0x56, 0x34, 0x12              // 0x12345678
};
#else
// 1) Stub_GetItemCap: mov eax, 20; ret  (B8 14 00 00 00 C3)
__declspec(allocate(".tcode")) uint8_t Stub_GetItemCap[16] = {
    0xB8, 0x14, 0x00, 0x00, 0x00,
    0xC3
};

// 2) Stub_ClampStat(int32_t val at [esp+4]): mov eax, [esp+4]; nop*10; ret
// Marker: 8B 44 24 04 90 90 90 90 90 90 90 90 C3
__declspec(allocate(".tcode")) uint8_t Stub_ClampStat[32] = {
    0x8B, 0x44, 0x24, 0x04,       // mov eax, [esp+4]
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90,
    0xC3
};

// 3) Stub_CallMoveSite(void* hero, float* vel, float* outDelta):
//    push [esp+12]; push [esp+12]; push [esp+12]; call CalcDelta; add esp, 12; ret
// Marker: FF 74 24 0C FF 74 24 0C FF 74 24 0C E8 00 00 00 00 83 C4 0C C3
__declspec(allocate(".tcode")) uint8_t Stub_CallMoveSite[32] = {
    0xFF, 0x74, 0x24, 0x0C,
    0xFF, 0x74, 0x24, 0x0C,
    0xFF, 0x74, 0x24, 0x0C,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x83, 0xC4, 0x0C,
    0xC3
};

// 4) Stub_AnchorWait
__declspec(allocate(".tcode")) uint8_t Stub_AnchorWait[16] = {
    0x44, 0x0F, 0xB7, 0xD2,
    0x4C, 0x8B, 0xC9,
    0xC3
};

// 5) Stub_EmitStolenTest(int32_t takeBranch):
//    mov eax, [esp+4]; test eax, eax; je +6 (to 0x0E); mov eax, 0x12345678; ret; mov eax, 0x55555555; ret
__declspec(allocate(".tcode")) uint8_t Stub_EmitStolenTest[32] = {
    0x8B, 0x44, 0x24, 0x04,       // mov eax, [esp+4]
    0x85, 0xC0,                   // test eax, eax
    0x74, 0x06,                   // je +6 -> offset 0x0E
    0xB8, 0x78, 0x56, 0x34, 0x12, // mov eax, 0x12345678
    0xC3,                         // ret
    0xB8, 0x55, 0x55, 0x55, 0x55, // mov eax, 0x55555555
    0xC3                          // ret
};
#endif

// 6) Phase 3 stubs (identical encodings on x64 and x86 __cdecl)
//    Stub_LiveDataTest: mov eax, 0x11111111; nop*10; ret
__declspec(allocate(".tcode")) uint8_t Stub_LiveDataTest[32] = {
    0xB8, 0x11, 0x11, 0x11, 0x11,
    0x90, 0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90, 0x90,
    0xC3
};

//    Stub_TogglePatch: mov eax, 0x22222222; nop*2; ret
__declspec(allocate(".tcode")) uint8_t Stub_TogglePatch[16] = {
    0xB8, 0x22, 0x22, 0x22, 0x22,
    0x90, 0x90,
    0xC3
};

//    Stub_ToggleCave: mov eax, 0x33333333; nop*5; ret
__declspec(allocate(".tcode")) uint8_t Stub_ToggleCave[32] = {
    0xB8, 0x33, 0x33, 0x33, 0x33,
    0x90, 0x90, 0x90, 0x90, 0x90,
    0xC3
};

} // namespace

extern "C" {

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_HelperAdd(uint32_t a, uint32_t b) {
    g_helperCalls += 1;
    return a + b;
}

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_CalcExp(PlayerData* p, uint32_t rawExp) {
    if (p && p->shield == 999) {
        return rawExp + 1;
    }
    return rawExp;
}

#if !defined(_WIN64)
#pragma comment(linker, "/EXPORT:Test_IsTrophyUnlocked=_Test_IsTrophyUnlocked@8")
#endif

__declspec(dllexport) __declspec(noinline) int32_t __stdcall Test_IsTrophyUnlocked(int32_t trophyId, int32_t extra) {
    (void)trophyId;
    (void)extra;
    return g_trophyZero;
}

__declspec(dllexport) __declspec(noinline) float __cdecl Test_GetFloatValue(float x) {
    return x + 1.0f;
}

__declspec(dllexport) __declspec(noinline) float __cdecl Test_ReturnEarlyFloat(float x) {
    return x + g_floatZero;
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_TraceProbe(uint32_t id, const char* tag) {
    g_traceCounter += id;
    if (tag && tag[0] == '\0') g_traceCounter += 1;
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_CalcDelta(void* hero, float* vel, float* outDelta) {
    (void)hero;
    if (vel && outDelta) {
        outDelta[0] = vel[0];
        outDelta[1] = vel[1];
        outDelta[2] = vel[2];
    }
}

__declspec(dllexport) __declspec(noinline) uintptr_t __cdecl Test_GetPlayerPtr() {
    return reinterpret_cast<uintptr_t>(&g_player);
}

struct Phase1Results {
    uint32_t winAttr;
    uint32_t strLen;
    float addF;
    uint32_t pad;
    double addD;
    float mixedF;
};

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_StrLen(const char* s) {
    return s ? static_cast<uint32_t>(std::strlen(s)) : 0u;
}

__declspec(dllexport) __declspec(noinline) float __cdecl Test_AddFloats(float a, float b) {
    return a + b;
}

__declspec(dllexport) __declspec(noinline) double __cdecl Test_AddDoubles(double a, double b) {
    return a + b;
}

__declspec(dllexport) __declspec(noinline) float __cdecl Test_MixedArgs(int32_t tag, float a, int32_t scale, float b) {
    return static_cast<float>(tag) + a * static_cast<float>(scale) + b;
}

__declspec(dllexport) __declspec(noinline) double __cdecl Test_ReturnEarlyDouble(double x) {
    return x + 1.0;
}

volatile uint32_t g_reloadSink = 0;
volatile uint32_t g_stressSalt = 0;

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_LastErrorTarget(int32_t x) {
    return x + 7;
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_Phase1CallProbe(Phase1Results* res) {
    if (res) {
        res->winAttr = INVALID_FILE_ATTRIBUTES;
        res->strLen = 0;
        res->addF = 0.0f;
        res->addD = 0.0;
        res->mixedF = 0.0f;
    }
}

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_FiberWork(uint32_t id, LPVOID switchTo) {
    if (switchTo) {
        SwitchToFiber(switchTo);
    }
    return id * 10u;
}

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_StressTarget(uint32_t x) {
    return x + 1u + g_stressSalt;
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_RequestReloadNow() {
    g_reloadSink += 1u;
}

volatile uint32_t g_p3Sink = 0;

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_BenchTarget(int32_t id, int32_t val) {
    return val + (id == 0x7FFFFFFE ? 1 : 0) + static_cast<int32_t>(g_p3Sink & 0u);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_HotVmTarget(int32_t x) {
    return x * 2 + static_cast<int32_t>(g_p3Sink & 0u);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_ToggleHook(int32_t x) {
    return x + 13 + static_cast<int32_t>(g_p3Sink & 0u);
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_MutatePhase3Vars(int32_t scale, int32_t flag, int32_t bufVal) {
    g_p3Sink = static_cast<uint32_t>(scale + flag + bufVal);
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_SetLiveToggle(int32_t val) {
    g_p3Sink = static_cast<uint32_t>(val * 3 + 7);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_Bug1LogLocals(int32_t x) {
    return x + (g_p3Sink == 0xDEAD0001u ? 1 : 0);
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_SetBug3Vars(int32_t feat, uint32_t bigLo, uint32_t bigHi) {
    g_p3Sink = static_cast<uint32_t>(feat) ^ bigLo ^ bigHi;
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_VarFilterTarget(int32_t x) {
    return x + (g_p3Sink == 0xDEAD0002u ? 2 : 0);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_BigConstFilterTarget(int32_t x) {
    return x + (g_p3Sink == 0xDEAD0003u ? 3 : 0);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_FloatFilterTarget(int32_t x) {
    return x + (g_p3Sink == 0xDEAD0004u ? 4 : 0);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_Issue5Target(int32_t x) {
    return x + (g_p3Sink == 0xDEAD0005u ? 5 : 0);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_BareReturn(int32_t mode) {
    return mode * 10 + (g_p3Sink == 0xDEAD0006u ? 6 : 0);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_ReadTickReturnCheck() {
    return (g_p3Sink == 0xDEAD0007u ? 7 : 0);
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_FsStringProbe(uint32_t* outFlags, char* outStr, uint32_t outCap) {
    if (outFlags) outFlags[0] = (g_p3Sink == 0xDEAD0008u ? 99u : 0u);
    if (outStr && outCap > 0) outStr[0] = '\0';
    return 0;
}

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Test_AudioOp(
    int32_t op, int32_t ch, const char* path, int32_t p1, int32_t p2, int32_t p3, int32_t p4, int32_t p5) {
    (void)op; (void)ch; (void)path; (void)p1; (void)p2; (void)p3; (void)p4; (void)p5;
    return -1 + (g_p3Sink == 0xDEAD0009u ? 1 : 0);
}

} // extern "C"

static void PatchMoveCallSite() {
#if defined(_WIN64)
    size_t callOff = 4;
#else
    size_t callOff = 12;
#endif
    uintptr_t from = reinterpret_cast<uintptr_t>(Stub_CallMoveSite + callOff);
    uintptr_t to = reinterpret_cast<uintptr_t>(&Test_CalcDelta);
    int32_t rel = static_cast<int32_t>(static_cast<intptr_t>(to) - static_cast<intptr_t>(from + 5));
    DWORD oldProt = 0;
    VirtualProtect(Stub_CallMoveSite, sizeof(Stub_CallMoveSite), PAGE_EXECUTE_READWRITE, &oldProt);
    std::memcpy(Stub_CallMoveSite + callOff + 1, &rel, 4);
    VirtualProtect(Stub_CallMoveSite, sizeof(Stub_CallMoveSite), oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), Stub_CallMoveSite, sizeof(Stub_CallMoveSite));
}

static std::string ReadWholeFile(const std::wstring& path) {
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    DWORD sz = GetFileSize(h, nullptr);
    std::string out;
    if (sz != INVALID_FILE_SIZE && sz > 0) {
        out.resize(sz);
        DWORD rd = 0;
        if (!ReadFile(h, &out[0], sz, &rd, nullptr)) {
            out.clear();
        } else {
            out.resize(rd);
        }
    }
    CloseHandle(h);
    return out;
}

static size_t CountLogOccurrences(const std::wstring& logPath, const std::string& needle) {
    std::string txt = ReadWholeFile(logPath);
    size_t cnt = 0;
    size_t pos = 0;
    while ((pos = txt.find(needle, pos)) != std::string::npos) {
        ++cnt;
        pos += needle.size();
    }
    return cnt;
}

static bool WaitForLogContains(const std::wstring& logPath, const std::string& needle, size_t minCount, int timeoutMs) {
    auto start = std::chrono::steady_clock::now();
    while (true) {
        if (CountLogOccurrences(logPath, needle) >= minCount) return true;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsed >= timeoutMs) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

struct FiberPairState {
    LPVOID mainFiber = nullptr;
    LPVOID fiberA = nullptr;
    LPVOID fiberB = nullptr;
    uint32_t resA = 0;
    uint32_t resB = 0;
};

static VOID WINAPI FiberAProc(LPVOID param) {
    auto* st = static_cast<FiberPairState*>(param);
    for (int i = 0; i < 20; ++i) {
        st->resA = Test_FiberWork(7, st->fiberB);
        SwitchToFiber(st->fiberB);
    }
    SwitchToFiber(st->mainFiber);
}

static VOID WINAPI FiberBProc(LPVOID param) {
    auto* st = static_cast<FiberPairState*>(param);
    for (int i = 0; i < 20; ++i) {
        st->resB = Test_FiberWork(13, st->fiberA);
        SwitchToFiber(st->mainFiber);
    }
    SwitchToFiber(st->mainFiber);
}

static size_t MeasureNearExecRwBytes() {
    uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uintptr_t lo = (exe > 0x10000000ULL) ? (exe - 0x10000000ULL) : 0x10000ULL;
    uintptr_t hi = exe + 0x10000000ULL;
    size_t total = 0;
    uintptr_t cur = lo;
    while (cur < hi) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & 0xFF) == PAGE_EXECUTE_READWRITE) {
            total += mbi.RegionSize;
        }
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cur) break;
        cur = next;
    }
    return total;
}

static std::wstring GetExeDirW() {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s(buf, len);
    size_t slash = s.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? s.substr(0, slash + 1) : L"";
}

static std::atomic<int> g_simSteamPresentCalls{0};
static std::atomic<int> g_simSteamMaxDepth{0};
static uintptr_t g_simSteamHookedAddr = 0;
using PFN_SimDX11Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
static PFN_SimDX11Present g_simSteamOrigPresent = nullptr;

static HRESULT STDMETHODCALLTYPE SimSteamPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    static thread_local int s_depth = 0;
    struct Guard {
        int& d;
        explicit Guard(int& v) : d(v) { ++d; }
        ~Guard() { --d; }
    } dg{s_depth};

    int prevMax = g_simSteamMaxDepth.load(std::memory_order_relaxed);
    while (s_depth > prevMax && !g_simSteamMaxDepth.compare_exchange_weak(prevMax, s_depth)) {}

    g_simSteamPresentCalls.fetch_add(1, std::memory_order_relaxed);
    if (s_depth > 4) {
        return E_FAIL; // fail fast if a loop ever occurred
    }
    return g_simSteamOrigPresent(sc, syncInterval, flags);
}

// Minimal instruction length decoder for common function prologues (x86/x64)
static size_t SimDecodeInsnLen(const uint8_t* p, bool is64, bool& outIsRel32Jmp, int32_t& outRel32) {
    outIsRel32Jmp = false;
    outRel32 = 0;
    size_t pos = 0;
    bool has66 = false;
    uint8_t rex = 0;
    while (pos < 8) {
        uint8_t b = p[pos];
        if (b == 0xF0 || b == 0xF2 || b == 0xF3 || b == 0x2E || b == 0x36 ||
            b == 0x3E || b == 0x26 || b == 0x64 || b == 0x65 || b == 0x66 || b == 0x67) {
            if (b == 0x66) has66 = true;
            ++pos;
        } else {
            break;
        }
    }
    if (is64 && (p[pos] & 0xF0) == 0x40) {
        rex = p[pos++];
    }
    uint8_t op = p[pos++];
    if (op == 0x90 || (op >= 0x50 && op <= 0x5F)) {
        return pos;
    }
    if (op == 0xE9) {
        outIsRel32Jmp = true;
        std::memcpy(&outRel32, p + pos, 4);
        return pos + 4;
    }
    if (op >= 0xB8 && op <= 0xBF) {
        if (is64 && (rex & 0x08)) return pos + 8;
        return pos + (has66 ? 2 : 4);
    }
    bool hasModRm = false;
    size_t immBytes = 0;
    if (op == 0x0F) {
        uint8_t op2 = p[pos++];
        if (op2 == 0x1E || op2 == 0x1F) hasModRm = true;
        else return 0;
    } else if (op == 0x89 || op == 0x8B || op == 0x8D || op == 0x85 || op == 0x33 || op == 0x39 || op == 0x3B || op == 0x2B || op == 0xFF) {
        hasModRm = true;
    } else if (op == 0x80 || op == 0x83 || op == 0xC6) {
        hasModRm = true;
        immBytes = 1;
    } else if (op == 0x81 || op == 0xC7) {
        hasModRm = true;
        immBytes = has66 ? 2 : 4;
    } else {
        return 0;
    }
    if (hasModRm) {
        uint8_t modrm = p[pos++];
        uint8_t mod = (modrm >> 6) & 3;
        uint8_t rm = modrm & 7;
        if (mod != 3) {
            bool hasSib = (rm == 4);
            uint8_t sibBase = 0;
            if (hasSib) sibBase = p[pos++] & 7;
            if (mod == 0 && rm == 5) {
                if (is64) return 0; // RIP-relative not expected in prologue; refuse rather than mis-relocate
                pos += 4;
            } else if (mod == 0 && hasSib && sibBase == 5) {
                pos += 4;
            } else if (mod == 1) {
                pos += 1;
            } else if (mod == 2) {
                pos += 4;
            }
        }
    }
    return pos + immBytes;
}

static bool InstallSimSteamDetour(uintptr_t targetAddr) {
#if defined(_WIN64)
    constexpr bool kIs64 = true;
#else
    constexpr bool kIs64 = false;
#endif
    const uint8_t* code = reinterpret_cast<const uint8_t*>(targetAddr);
    size_t stolen = 0;
    uint8_t caveBuf[128] = {};
    size_t trampPos = 32;

    // Allocate an RWX cave within +-2GB of targetAddr
    uintptr_t caveAddr = 0;
    for (uintptr_t off = 0x10000; off < 0x40000000ULL; off += 0x10000) {
        for (int dir = 0; dir < 2; ++dir) {
            uintptr_t tryAddr = (dir == 0) ? (targetAddr + off) : ((targetAddr > off) ? (targetAddr - off) : 0);
            tryAddr &= ~uintptr_t(0xFFFF);
            if (!tryAddr) continue;
            void* p = VirtualAlloc(reinterpret_cast<LPVOID>(tryAddr), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) {
                intptr_t d = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(p)) - static_cast<intptr_t>(targetAddr);
                if (d > -0x70000000LL && d < 0x70000000LL) {
                    caveAddr = reinterpret_cast<uintptr_t>(p);
                    break;
                }
                VirtualFree(p, 0, MEM_RELEASE);
            }
        }
        if (caveAddr) break;
    }
    if (!caveAddr) return false;

    while (stolen < 5) {
        bool isRelJmp = false;
        int32_t rel32 = 0;
        size_t len = SimDecodeInsnLen(code + stolen, kIs64, isRelJmp, rel32);
        if (len == 0 || stolen + len > 32) return false;
        if (isRelJmp) {
            uintptr_t jmpDest = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr + stolen + len) + rel32);
#if defined(_WIN64)
            caveBuf[trampPos + 0] = 0xFF;
            caveBuf[trampPos + 1] = 0x25;
            uint32_t z = 0;
            std::memcpy(caveBuf + trampPos + 2, &z, 4);
            std::memcpy(caveBuf + trampPos + 6, &jmpDest, 8);
            trampPos += 14;
#else
            int32_t newRel = static_cast<int32_t>(static_cast<intptr_t>(jmpDest) - static_cast<intptr_t>(caveAddr + trampPos + 5));
            caveBuf[trampPos] = 0xE9;
            std::memcpy(caveBuf + trampPos + 1, &newRel, 4);
            trampPos += 5;
#endif
        } else {
            std::memcpy(caveBuf + trampPos, code + stolen, len);
            trampPos += len;
        }
        stolen += len;
    }

    uintptr_t resumeVa = targetAddr + stolen;
#if defined(_WIN64)
    caveBuf[0] = 0xFF;
    caveBuf[1] = 0x25;
    uint32_t z = 0;
    uintptr_t detourVa = reinterpret_cast<uintptr_t>(&SimSteamPresent);
    std::memcpy(caveBuf + 2, &z, 4);
    std::memcpy(caveBuf + 6, &detourVa, 8);

    caveBuf[trampPos + 0] = 0xFF;
    caveBuf[trampPos + 1] = 0x25;
    std::memcpy(caveBuf + trampPos + 2, &z, 4);
    std::memcpy(caveBuf + trampPos + 6, &resumeVa, 8);
#else
    int32_t detourRel = static_cast<int32_t>(static_cast<intptr_t>(reinterpret_cast<uintptr_t>(&SimSteamPresent)) - static_cast<intptr_t>(caveAddr + 5));
    caveBuf[0] = 0xE9;
    std::memcpy(caveBuf + 1, &detourRel, 4);

    int32_t resRel = static_cast<int32_t>(static_cast<intptr_t>(resumeVa) - static_cast<intptr_t>(caveAddr + trampPos + 5));
    caveBuf[trampPos] = 0xE9;
    std::memcpy(caveBuf + trampPos + 1, &resRel, 4);
#endif

    std::memcpy(reinterpret_cast<void*>(caveAddr), caveBuf, sizeof(caveBuf));
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(caveAddr), sizeof(caveBuf));
    g_simSteamOrigPresent = reinterpret_cast<PFN_SimDX11Present>(caveAddr + 32);
    g_simSteamHookedAddr = targetAddr;

    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(targetAddr), stolen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    uint8_t patch[32];
    std::memset(patch, 0x90, stolen);
    int32_t caveRel = static_cast<int32_t>(static_cast<intptr_t>(caveAddr) - static_cast<intptr_t>(targetAddr + 5));
    patch[0] = 0xE9;
    std::memcpy(patch + 1, &caveRel, 4);
    std::memcpy(reinterpret_cast<void*>(targetAddr), patch, stolen);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(targetAddr), stolen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(targetAddr), stolen);
    return true;
}

static volatile uint64_t g_overflowSink = 0;

__declspec(noinline) static uint64_t TriggerStackOverflow(uint64_t depth) {
    volatile uint8_t pad[1024];
    pad[0] = static_cast<uint8_t>(depth);
    pad[1023] = static_cast<uint8_t>(depth >> 8);
    g_overflowSink += pad[0] + pad[1023];
    if (depth == 0xFFFFFFFFFFFFULL) return 0;
    return TriggerStackOverflow(depth + 1) + 1;
}

#define ASSERT_TRUE(cond, msg) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__); \
            return 1; \
        } \
    } while (0)

int main(int argc, char** argv) {
    if (Stub_AnchorWait[0] == 0xFF) return 99;
    PatchMoveCallSite();

    bool noRedirectCheck = false;
    bool targetExeSkipCheck = false;
    bool proxySmokeWinmm = false;
    bool proxySmokeXinput = false;
    bool proxySmokeChain = false;
    bool steamOverlayCompat = false;
    bool crashOverflowTest = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--no-redirect-check") == 0) {
            noRedirectCheck = true;
        } else if (std::strcmp(argv[i], "--target-exe-skip-check") == 0) {
            targetExeSkipCheck = true;
        } else if (std::strcmp(argv[i], "--proxy-smoke-winmm") == 0) {
            proxySmokeWinmm = true;
        } else if (std::strcmp(argv[i], "--proxy-smoke-xinput") == 0) {
            proxySmokeXinput = true;
        } else if (std::strcmp(argv[i], "--proxy-smoke-chain") == 0) {
            proxySmokeChain = true;
        } else if (std::strcmp(argv[i], "--steam-overlay-compat") == 0) {
            steamOverlayCompat = true;
        } else if (std::strcmp(argv[i], "--crash-overflow-test") == 0) {
            crashOverflowTest = true;
        }
    }

    std::wstring exeDir = GetExeDirW();
    std::wstring logPath = exeDir + L"modloader.log";
    std::wstring modPath = exeDir + L"mods\\01_suite.txt";

    if (proxySmokeWinmm) {
        HMODULE h = LoadLibraryW((exeDir + L"winmm.dll").c_str());
        ASSERT_TRUE(h != nullptr, "Failed to load local winmm.dll proxy");
        ASSERT_TRUE(GetProcAddress(h, "GetFileVersionInfoW") == nullptr,
                    "winmm.dll must NOT export version.dll symbols");
        using PFN_TimeGetTime = DWORD(WINAPI*)();
        auto fnTimeGetTime = reinterpret_cast<PFN_TimeGetTime>(
            reinterpret_cast<void*>(GetProcAddress(h, "timeGetTime")));
        ASSERT_TRUE(fnTimeGetTime != nullptr, "winmm.dll missing timeGetTime export");
        DWORD t = fnTimeGetTime();
        ASSERT_TRUE(t > 0, "winmm.dll timeGetTime returned 0");
        std::printf("[PASS] Proxy smoke test (winmm.dll) succeeded!\n");
        return 0;
    }

    if (proxySmokeXinput) {
        HMODULE h = LoadLibraryW((exeDir + L"xinput1_4.dll").c_str());
        ASSERT_TRUE(h != nullptr, "Failed to load local xinput1_4.dll proxy");
        ASSERT_TRUE(GetProcAddress(h, "GetFileVersionInfoW") == nullptr,
                    "xinput1_4.dll must NOT export version.dll symbols");
        ASSERT_TRUE(GetProcAddress(h, MAKEINTRESOURCEA(1)) == nullptr,
                    "xinput1_4.dll must NOT export DllMain as ordinal 1");
        using PFN_XInputGetState = DWORD(WINAPI*)(DWORD, void*);
        auto fnGetState = reinterpret_cast<PFN_XInputGetState>(
            reinterpret_cast<void*>(GetProcAddress(h, "XInputGetState")));
        auto fnGetStateEx = reinterpret_cast<PFN_XInputGetState>(
            reinterpret_cast<void*>(GetProcAddress(h, MAKEINTRESOURCEA(100))));
        ASSERT_TRUE(fnGetState != nullptr, "xinput1_4.dll missing XInputGetState export");
        ASSERT_TRUE(fnGetStateEx != nullptr, "xinput1_4.dll missing ordinal 100 export");
        uint8_t stateBuf[32] = {};
        DWORD r1 = fnGetState(0, stateBuf);
        DWORD r2 = fnGetStateEx(0, stateBuf);
        ASSERT_TRUE(r1 == ERROR_SUCCESS || r1 == ERROR_DEVICE_NOT_CONNECTED,
                    "xinput1_4.dll XInputGetState returned unexpected code");
        ASSERT_TRUE(r2 == ERROR_SUCCESS || r2 == ERROR_DEVICE_NOT_CONNECTED,
                    "xinput1_4.dll ordinal 100 returned unexpected code");
        std::printf("[PASS] Proxy smoke test (xinput1_4.dll named + ordinal 100) succeeded!\n");
        return 0;
    }

    if (proxySmokeChain) {
        SetCurrentDirectoryW(L"C:\\Windows");
        HMODULE h = LoadLibraryW((exeDir + L"winmm.dll").c_str());
        ASSERT_TRUE(h != nullptr, "Failed to load local winmm.dll proxy for ChainDll test");
        using PFN_TimeGetTime = DWORD(WINAPI*)();
        auto fnTimeGetTime = reinterpret_cast<PFN_TimeGetTime>(
            reinterpret_cast<void*>(GetProcAddress(h, "timeGetTime")));
        ASSERT_TRUE(fnTimeGetTime != nullptr, "winmm.dll missing timeGetTime export");
        SetLastError(12345);
        DWORD t = fnTimeGetTime();
        DWORD errAfter = GetLastError();
        ASSERT_TRUE(t > 0, "winmm.dll timeGetTime via ChainDll returned 0");
        ASSERT_TRUE(errAfter == 12345, "ResolveProxyExport clobbered GetLastError() on cold resolution");
        ASSERT_TRUE(GetModuleHandleW(L"winmm_chain.dll") != nullptr,
                    "Relative ChainDll=sub\\winmm_chain.dll did not resolve via g_proxyDllDir");
        ASSERT_TRUE(WaitForLogContains(logPath, "Proxy forwarding via ChainDll:", 1, 5000),
                    "Pre-init ChainDll log line missing from modloader.log");
        std::string logTxt = ReadWholeFile(logPath);
        ASSERT_TRUE(logTxt.find("winmm_chain.dll") != std::string::npos,
                    "modloader.log missing winmm_chain.dll path");
        std::printf("[PASS] Proxy smoke test (relative ChainDll + LastError + early log) succeeded!\n");
        return 0;
    }

    if (steamOverlayCompat) {
        HMODULE hD3d11 = LoadLibraryW(L"d3d11.dll");
        ASSERT_TRUE(hD3d11 != nullptr, "Failed loading d3d11.dll in steam-overlay-compat");
        using PFN_D3D11Create = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
            const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        auto fnCreate = reinterpret_cast<PFN_D3D11Create>(
            reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
        ASSERT_TRUE(fnCreate != nullptr, "D3D11CreateDeviceAndSwapChain missing");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TMLSteamCompatWnd";
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"SteamCompat", WS_OVERLAPPEDWINDOW,
                                    0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
        ASSERT_TRUE(hwnd != nullptr, "CreateWindowExW failed in steam-overlay-compat");

        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 1;
        sd.BufferDesc.Width = 640;
        sd.BufferDesc.Height = 480;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        IDXGISwapChain* sc1 = nullptr;
        ID3D11Device* dev1 = nullptr;
        ID3D11DeviceContext* ctx1 = nullptr;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                              D3D11_SDK_VERSION, &sd, &sc1, &dev1, &fl, &ctx1);
        if (FAILED(hr)) {
            hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &sc1, &dev1, &fl, &ctx1);
        }
        ASSERT_TRUE(SUCCEEDED(hr) && sc1 != nullptr, "Initial D3D11CreateDeviceAndSwapChain failed");

        void** vt1 = *reinterpret_cast<void***>(sc1);
        uintptr_t dxgiPresent = reinterpret_cast<uintptr_t>(vt1[8]);
        HMODULE hSysDxgi = GetModuleHandleW(L"dxgi.dll");
        HMODULE presentMod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(dxgiPresent), &presentMod);
        ASSERT_TRUE(hSysDxgi != nullptr && presentMod == hSysDxgi,
                    "Initial IDXGISwapChain::Present not in dxgi.dll");
        ASSERT_TRUE(InstallSimSteamDetour(dxgiPresent),
                    "Failed installing simulated Steam inline detour on dxgi!Present");

        sc1->Release();
        ctx1->Release();
        dev1->Release();

        // Now load TxtModLoader (xinput1_3.dll) and wait for its DX11 inline hook
        HMODULE hTml = LoadLibraryW((exeDir + L"xinput1_3.dll").c_str());
        ASSERT_TRUE(hTml != nullptr, "Failed loading local xinput1_3.dll in steam-overlay-compat");
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] DX11 IDXGISwapChain inline hooks installed.", 1, 5000),
                    "Timed out waiting for DX11 inline hooks in steam-overlay-compat");

        // Create second swapchain (simulates game creating/recreating its swapchain after TML hooked)
        IDXGISwapChain* sc2 = nullptr;
        ID3D11Device* dev2 = nullptr;
        ID3D11DeviceContext* ctx2 = nullptr;
        hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &sd, &sc2, &dev2, &fl, &ctx2);
        if (FAILED(hr)) {
            hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &sc2, &dev2, &fl, &ctx2);
        }
        ASSERT_TRUE(SUCCEEDED(hr) && sc2 != nullptr, "Second D3D11CreateDeviceAndSwapChain failed");

        void** vt2 = *reinterpret_cast<void***>(sc2);
        uintptr_t curPresent = reinterpret_cast<uintptr_t>(vt2[8]);
        ASSERT_TRUE(curPresent == g_simSteamHookedAddr,
                    "IDXGISwapChain vtable[8] was overwritten; Steam IsAlreadyHooked would re-hook and loop!");
        ASSERT_TRUE(*reinterpret_cast<const uint8_t*>(curPresent) == 0xE9,
                    "dxgi!Present does not start with inline E9 detour");

        for (int f = 0; f < 5; ++f) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            HRESULT phr = sc2->Present(0, 0);
            ASSERT_TRUE(SUCCEEDED(phr), "sc2->Present failed in steam-overlay-compat");
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        HRESULT rhr = sc2->ResizeBuffers(0, 320, 240, DXGI_FORMAT_UNKNOWN, 0);
        ASSERT_TRUE(SUCCEEDED(rhr), "sc2->ResizeBuffers failed in steam-overlay-compat");
        ASSERT_TRUE(SUCCEEDED(sc2->Present(0, 0)), "Post-resize Present failed in steam-overlay-compat");

        ASSERT_TRUE(g_simSteamPresentCalls.load() >= 5,
                    "Simulated Steam Present hook was bypassed or did not run");
        ASSERT_TRUE(g_simSteamMaxDepth.load() == 1,
                    "Simulated Steam Present experienced recursion!");
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] First overlay frame rendered (DX11).", 1, 2000),
                    "TML DX11 overlay did not render with simulated Steam hook active");

        sc2->Release();
        ctx2->Release();
        dev2->Release();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        std::printf("[PASS] Steam overlay compatibility test succeeded (calls=%d, maxDepth=%d)!\n",
                    g_simSteamPresentCalls.load(), g_simSteamMaxDepth.load());
        return 0;
    }

    if (crashOverflowTest) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        HMODULE hTml = LoadLibraryW((exeDir + L"xinput1_3.dll").c_str());
        ASSERT_TRUE(hTml != nullptr, "Failed loading local xinput1_3.dll in crash-overflow-test");
        ASSERT_TRUE(WaitForLogContains(logPath, "Crash logger: INSTALLED", 1, 5000),
                    "Timed out waiting for Crash logger: INSTALLED");
        uint64_t r = TriggerStackOverflow(1);
        std::printf("unreachable %llu\n", static_cast<unsigned long long>(r));
        return 0;
    }

    if (targetExeSkipCheck) {
        DWORD dummy = 0;
        DWORD vsz = GetFileVersionInfoSizeW(L"kernel32.dll", &dummy);
        ASSERT_TRUE(vsz > 0, "[Bug2] Proxy forwarding GetFileVersionInfoSizeW failed when TargetExe did not match");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::string logTxt = ReadWholeFile(logPath);
        ASSERT_TRUE(logTxt == "SENTINEL_LOG_DO_NOT_ROTATE",
                    "[Bug2] Non-matching TargetExe modified or rotated modloader.log");
        ASSERT_TRUE(GetFileAttributesW((exeDir + L"modloader.prev.log").c_str()) == INVALID_FILE_ATTRIBUTES,
                    "[Bug2] Non-matching TargetExe created modloader.prev.log");
        LPTOP_LEVEL_EXCEPTION_FILTER prevUef = SetUnhandledExceptionFilter(nullptr);
        SetUnhandledExceptionFilter(prevUef);
        if (prevUef) {
            HMODULE uefMod = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(prevUef), &uefMod);
            HMODULE selfProxy = GetModuleHandleW(L"version.dll");
            ASSERT_TRUE(uefMod != selfProxy, "[Bug2] Non-matching TargetExe installed crash handler UEF");
        }
        std::printf("[PASS] TargetExe early-exit check succeeded!\n");
        return 0;
    }

    if (noRedirectCheck) {
        ASSERT_TRUE(WaitForLogContains(logPath, "Load complete:", 1, 5000),
                    "Timed out waiting for Load complete in no-redirect mode");
        HMODULE hKb = GetModuleHandleW(L"kernelbase.dll");
        FARPROC pCfW = hKb ? GetProcAddress(hKb, "CreateFileW") : nullptr;
        ASSERT_TRUE(pCfW != nullptr, "kernelbase!CreateFileW missing");
        const uint8_t* code = reinterpret_cast<const uint8_t*>(pCfW);
        ASSERT_TRUE(code[0] != 0xE9, "[BUG-9] CreateFileW should NOT be hooked when no redirect rules and empty mods\\files");
        std::string logTxt = ReadWholeFile(logPath);
        ASSERT_TRUE(logTxt.find("FileRedirect Win32 API hooks:") == std::string::npos,
                    "[BUG-9] FileRedirect hooks were installed unexpectedly");
        std::printf("[PASS] No-redirect check succeeded!\n");
        return 0;
    }

    // 1. Verify real proxy forwarding through version.dll
    DWORD dummyHandle = 0;
    DWORD verSize = GetFileVersionInfoSizeW(L"kernel32.dll", &dummyHandle);
    ASSERT_TRUE(verSize > 0, "GetFileVersionInfoSizeW through proxy returned 0");
    std::string verBuf(verSize, '\0');
    ASSERT_TRUE(GetFileVersionInfoW(L"kernel32.dll", 0, verSize, verBuf.data()) != FALSE,
                "GetFileVersionInfoW through proxy failed");
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    ASSERT_TRUE(VerQueryValueW(verBuf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) != FALSE &&
                ffi != nullptr && ffi->dwSignature == 0xFEEF04BDu,
                "VerQueryValueW returned invalid VS_FIXEDFILEINFO");

    // 2. Wait for initial mod load
    ASSERT_TRUE(WaitForLogContains(logPath, "Load complete:", 1, 5000),
                "Timed out waiting for TxtModLoader initial Load complete");

    // 3. Test [Patch] u32 via AOB
    using FnGetCap = uint32_t(__cdecl*)();
    auto fnGetCap = reinterpret_cast<FnGetCap>(reinterpret_cast<void*>(Stub_GetItemCap));
    ASSERT_TRUE(fnGetCap() == 255, "Patch u32 ItemCap did not change 20 -> 255");

    // 4. Test [Codecave] runtime ASM clamp
    using FnClamp = int32_t(__cdecl*)(int32_t);
    auto fnClamp = reinterpret_cast<FnClamp>(reinterpret_cast<void*>(Stub_ClampStat));
    ASSERT_TRUE(fnClamp(50000) == 32767, "Codecave clamp upper bound failed");
    ASSERT_TRUE(fnClamp(-15) == 0, "Codecave clamp lower bound failed");
    ASSERT_TRUE(fnClamp(1234) == 1234, "Codecave clamp pass-through failed");

    // 5. Test [Tick] updating g_player.shield -> 999
    {
        bool tickOk = false;
        for (int i = 0; i < 40; ++i) {
            if (g_player.shield == 999) {
                tickOk = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        ASSERT_TRUE(tickOk, "[Tick] did not set g_player.shield to 999");
    }

    // 6. Test [Hook] on_enter + on_leave + call(@HelperAdd)
    g_helperCalls = 0;
    uint32_t exp = Test_CalcExp(&g_player, 100);
    // Test_CalcExp sees shield==999 -> returns (100*2)+1 = 201, then on_leave adds call(HelperAdd, 10, 5)=15 -> 216
    ASSERT_TRUE(exp == 216 && g_helperCalls == 1, "[Hook] on_enter/on_leave/call(@HelperAdd) mismatch");

    // 7. Test [Hook] return_val early return (including __stdcall stack cleanup on x86!)
    for (int k = 0; k < 5; ++k) {
        ASSERT_TRUE(Test_IsTrophyUnlocked(42, 7) == 1, "[Hook] return_val(1) failed");
    }

    // 8. Test float return preservation (on_leave modifying fret, and freturn_val early return)
    float fScaled = Test_GetFloatValue(5.0f); // (5+1) * 2.5 = 15.0f
    ASSERT_TRUE(fScaled > 14.99f && fScaled < 15.01f, "[Hook] on_leave fret scaling failed");
    float fEarly = Test_ReturnEarlyFloat(3.0f); // freturn_val(7.5)
    ASSERT_TRUE(fEarly > 7.49f && fEarly < 7.51f, "[Hook] freturn_val(7.5) failed");

    // 9. Test [Hook] call_site=true
    using FnMoveSite = void(__cdecl*)(void*, float*, float*);
    auto fnMove = reinterpret_cast<FnMoveSite>(reinterpret_cast<void*>(Stub_CallMoveSite));
    float vel[3] = { 2.0f, 0.0f, -4.0f };
    float delta[3] = { 0.0f, 0.0f, 0.0f };
    fnMove(&g_player, vel, delta); // scaled by 3.0x -> {6.0, 0.0, -12.0}
    ASSERT_TRUE(delta[0] > 5.99f && delta[0] < 6.01f && delta[2] < -11.99f && delta[2] > -12.01f,
                "[Hook] call_site=true scaling failed");

    // 10. Test [Trace] logging
    Test_TraceProbe(777, "BossDrop");
    ASSERT_TRUE(WaitForLogContains(logPath, "[TRACE:ProbeTest #1] id=777 tag=BossDrop", 1, 2000),
                "[Trace] output missing from modloader.log");

    // 11. Test [FileRedirect] CreateFileW and CreateFileA
    {
        HANDLE hw = CreateFileW(L"data\\test_override.txt", GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_TRUE(hw != INVALID_HANDLE_VALUE, "[FileRedirect] CreateFileW failed");
        char buf[64] = {};
        DWORD read = 0;
        ReadFile(hw, buf, sizeof(buf) - 1, &read, nullptr);
        CloseHandle(hw);
        ASSERT_TRUE(std::strstr(buf, "MODDED_ASSET_OK") != nullptr, "[FileRedirect] CreateFileW wrong contents");

        HANDLE ha = CreateFileA("data\\test_override.txt", GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_TRUE(ha != INVALID_HANDLE_VALUE, "[FileRedirect] CreateFileA failed");
        std::memset(buf, 0, sizeof(buf));
        read = 0;
        ReadFile(ha, buf, sizeof(buf) - 1, &read, nullptr);
        CloseHandle(ha);
        ASSERT_TRUE(std::strstr(buf, "MODDED_ASSET_OK") != nullptr, "[FileRedirect] CreateFileA wrong contents");

        // BUG-9: invalid/null pointer safety in FileRedirect
        ASSERT_TRUE(GetFileAttributesA(nullptr) == INVALID_FILE_ATTRIBUTES,
                    "[BUG-9] GetFileAttributesA(nullptr) unexpected return");
    }

    // 11a. Phase 1 bug regression tests (BUG-3, BUG-5, BUG-6, BUG-7)
    {
        // BUG-3 & BUG-6: call() string first arg without ABI + x64 XMM float/double/mixed args
        Phase1Results p1{};
        Test_Phase1CallProbe(&p1);
        const volatile Phase1Results* vp1 = &p1;
        ASSERT_TRUE(vp1->winAttr != INVALID_FILE_ATTRIBUTES && (vp1->winAttr & FILE_ATTRIBUTE_DIRECTORY) != 0,
                    "[BUG-3] call(@GetFileAttrA, \"C:\\\\Windows\") failed");
        ASSERT_TRUE(vp1->strLen == 10, "[BUG-3] call(@TestStrLen, \"HelloWorld\") failed");
        ASSERT_TRUE(vp1->addF > 3.74f && vp1->addF < 3.76f, "[BUG-6] fcall(@AddFloats) failed");
        ASSERT_TRUE(vp1->addD > 3.74 && vp1->addD < 3.76, "[BUG-6] dcall(@AddDoubles) failed");
        ASSERT_TRUE(vp1->mixedF > 13.49f && vp1->mixedF < 13.51f, "[BUG-6] fcall(@MixedArgs) failed");

        double dEarly = Test_ReturnEarlyDouble(1.0);
        ASSERT_TRUE(dEarly > 9.124 && dEarly < 9.126, "[BUG-6] dreturn_val(9.125) failed");

        // BUG-5: emit_stolen relocation with short je + [rip+disp32] at non-zero emitOffset
        using FnEmitStolen = uint32_t(__cdecl*)(int32_t);
        auto fnEmitStolen = reinterpret_cast<FnEmitStolen>(reinterpret_cast<void*>(Stub_EmitStolenTest));
        ASSERT_TRUE(fnEmitStolen(0) == 0x55555555u, "[BUG-5] emit_stolen taken branch failed");
        ASSERT_TRUE(fnEmitStolen(1) == 0x12345778u, "[BUG-5] emit_stolen fallthrough/reloc failed");

        // BUG-7: GetLastError() preserved across [Hook] (with mem read + log) and [FileRedirect]
        SetLastError(5);
        int32_t leVal = Test_LastErrorTarget(42);
        DWORD errAfterHook = GetLastError();
        ASSERT_TRUE(leVal == 49 && errAfterHook == 5, "[BUG-7] [Hook] clobbered GetLastError()");

        SetLastError(5);
        DWORD attr = GetFileAttributesA("data\\test_override.txt");
        DWORD errAfterRedir = GetLastError();
        ASSERT_TRUE(attr != INVALID_FILE_ATTRIBUTES && errAfterRedir == 5,
                    "[BUG-7] [FileRedirect] clobbered GetLastError()");
    }

    // 11a2. Bug report regression tests (Bug 1, Bug 3, Issue 4, Issue 5, Issue 6 + safety check)
    {
        // Bug 1: log() local variable interpolation + :x / :#x / :X / :#X formatting
        ASSERT_TRUE(Test_Bug1LogLocals(7) == 7, "[Bug1] Test_Bug1LogLocals return mismatch");
        ASSERT_TRUE(WaitForLogContains(logPath, "Bug1Log: a=1 b=5 raw=0x1a pre=0x1a upper=1A preU=0x1A p=107", 1, 2000),
                    "[Bug1] log() local-variable interpolation or :x/:#x formatting mismatch");

        // Bug 3: $Var native fast-reject stub (32/64-bit int, float fallback)
        ASSERT_TRUE(Test_VarFilterTarget(5) == 5, "[Bug3] $FeatureActive==1 should reject when 0");
        ASSERT_TRUE(Test_BigConstFilterTarget(5) == 5, "[Bug3] $BigConstVar==0x100000005 must reject when value is 5");
        ASSERT_TRUE(Test_FloatFilterTarget(5) == 305, "[Bug3] $FloatFilterVar==1.5 should match via VM fallback");

        Test_SetBug3Vars(1, 5u, 1u); // $FeatureActive = 1, $BigConstVar = 0x100000005
        ASSERT_TRUE(Test_VarFilterTarget(5) == 105, "[Bug3] $FeatureActive==1 should match when 1");
        ASSERT_TRUE(Test_BigConstFilterTarget(5) == 205, "[Bug3] $BigConstVar==0x100000005 should match");
        ASSERT_TRUE(Test_FloatFilterTarget(5) == 305, "[Bug3] $FloatFilterVar==1.5 should still match");

#if defined(_WIN64)
        std::string bug3Log = ReadWholeFile(logPath);
        ASSERT_TRUE(bug3Log.find("[Hook] 'Bug3VarFilterHook' installed") != std::string::npos &&
                    bug3Log.find("native_filter=1") != std::string::npos,
                    "[Bug3] Bug3VarFilterHook should report native_filter=1 on x64");
        auto checkNativeFlag = [&](const char* hookName, const char* expectedFlag) {
            std::string needle = std::string("[Hook] '") + hookName + "' installed";
            size_t pos = bug3Log.find(needle);
            if (pos == std::string::npos) return false;
            size_t nl = bug3Log.find('\n', pos);
            std::string line = (nl == std::string::npos) ? bug3Log.substr(pos) : bug3Log.substr(pos, nl - pos);
            return line.find(expectedFlag) != std::string::npos;
        };
        ASSERT_TRUE(checkNativeFlag("Bug3VarFilterHook", "native_filter=1"),
                    "[Bug3] Bug3VarFilterHook did not lower to native_filter=1 on x64");
        ASSERT_TRUE(checkNativeFlag("Bug3BigConstFilterHook", "native_filter=1"),
                    "[Bug3] Bug3BigConstFilterHook did not lower to native_filter=1 on x64");
        ASSERT_TRUE(checkNativeFlag("Bug3FloatFilterHook", "native_filter=0"),
                    "[Bug3] Bug3FloatFilterHook must fall back to native_filter=0 for float $Var");
#endif

        // Issue 4: late-loaded module deferral (auto-defer + wait_module) via LdrRegisterDllNotification
        ASSERT_TRUE(GetModuleHandleW(L"late_mod_test.dll") == nullptr,
                    "[Issue4] late_mod_test.dll must NOT be loaded before explicit LoadLibraryW");
        ASSERT_TRUE(WaitForLogContains(logPath, "[Deferred]", 2, 2000),
                    "[Issue4] Expected [Deferred] log entries for Bug4LateHook and WaitModuleTest");

        HMODULE hLate = LoadLibraryW((exeDir + L"late_mod_test.dll").c_str());
        ASSERT_TRUE(hLate != nullptr, "[Issue4] Failed loading late_mod_test.dll");
        ASSERT_TRUE(WaitForLogContains(logPath, "[Deferred] Applied ", 1, 5000),
                    "[Issue4] Timed out waiting for deferred batch commit");
        ASSERT_TRUE(WaitForLogContains(logPath, "[Hook] 'Bug4LateHook' installed", 1, 2000),
                    "[Issue4] Timed out waiting for deferred Bug4LateHook install");
        ASSERT_TRUE(WaitForLogContains(logPath, "[Patch] 'LateModuleDataPatch'", 1, 2000),
                    "[Issue4] Timed out waiting for wait_module LateModuleDataPatch install");

        using FnLateAddOne = int32_t(__cdecl*)(int32_t);
        using FnLatePatchVal = uint32_t(__cdecl*)();
        auto fnLateAdd = reinterpret_cast<FnLateAddOne>(reinterpret_cast<void*>(GetProcAddress(hLate, "Late_AddOne")));
        auto fnLateVal = reinterpret_cast<FnLatePatchVal>(reinterpret_cast<void*>(GetProcAddress(hLate, "Late_PatchVal")));
        ASSERT_TRUE(fnLateAdd != nullptr && fnLateVal != nullptr, "[Issue4] late_mod_test.dll exports missing");
        int32_t lateAddRes = fnLateAdd(10);
        uint32_t latePatchRes = fnLateVal();
        if (lateAddRes != 61 || latePatchRes != 0x55667788u) {
            std::fprintf(stderr, "[Issue4] lateAdd=%d (expected 61) latePatch=0x%08X (expected 0x55667788)\n",
                         lateAddRes, latePatchRes);
        }
        ASSERT_TRUE(lateAddRes == 61, "[Issue4] Deferred Bug4LateHook did not run on Late_AddOne(10)");
        ASSERT_TRUE(latePatchRes == 0x55667788u, "[Issue4] wait_module LateModuleDataPatch did not patch g_lateData");

#if defined(_WIN64)
        {
            std::string llog = ReadWholeFile(logPath);
            std::string needle = "[Hook] 'Bug4LateHook' installed";
            size_t pos = llog.find(needle);
            ASSERT_TRUE(pos != std::string::npos, "[Issue4] Bug4LateHook install log missing");
            size_t nl = llog.find('\n', pos);
            std::string line = (nl == std::string::npos) ? llog.substr(pos) : llog.substr(pos, nl - pos);
            ASSERT_TRUE(line.find("native_filter=1") != std::string::npos,
                        "[Bug3/Issue4] Deferred late-DLL $Var hook must lower to native_filter=1 on x64");
        }
#endif

        // Load unrelated DLL and re-LoadLibrary late_mod_test.dll to verify idempotency
        LoadLibraryW(L"shlwapi.dll");
        HMODULE hLate2 = LoadLibraryW((exeDir + L"late_mod_test.dll").c_str());
        if (hLate2) FreeLibrary(hLate2);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        ASSERT_TRUE(CountLogOccurrences(logPath, "[Hook] 'Bug4LateHook' installed") == 1,
                    "[Issue4] Deferred Bug4LateHook installed more than once");
        ASSERT_TRUE(CountLogOccurrences(logPath, "[Patch] 'LateModuleDataPatch'") == 1,
                    "[Issue4] Deferred LateModuleDataPatch installed more than once");

        // Issue 5: { ... } lexer handles escaped quotes, \\, //, #, and ; inside strings/comments
        ASSERT_TRUE(Test_Issue5Target(5) == 16, "[Issue5] Test_Issue5Target return mismatch");
        ASSERT_TRUE(WaitForLogContains(logPath, "Issue5Multi: step 1; \"quoted\"; \\; end a=15", 1, 2000),
                    "[Issue5] Multi-line brace lexer log mismatch");
        ASSERT_TRUE(WaitForLogContains(logPath, "Issue5Single: ok; \"q\"; \\; done", 1, 2000),
                    "[Issue5] Single-line brace lexer log mismatch");

        // Issue 6: bare return semantics in on_enter, on_leave, and [Tick]
        ASSERT_TRUE(Test_BareReturn(1) == 13, "[Issue6] Bare return in on_enter must continue into target and on_leave");
        ASSERT_TRUE(Test_BareReturn(2) == 1020, "[Issue6] Bare return in on_leave must preserve rax/eax");
        ASSERT_TRUE(Test_BareReturn(3) == 1037, "[Issue6] Normal on_enter+on_leave path mismatch");
        bool tickRetOk = false;
        for (int i = 0; i < 40; ++i) {
            if (Test_ReadTickReturnCheck() == 1) {
                tickRetOk = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        ASSERT_TRUE(tickRetOk, "[Issue6] Bare return in [Tick] failed or executed trailing statement");

        // Issue 6 parse rejections + optional skip_original() + call_site=true rejection
        std::string valLog = ReadWholeFile(logPath);
        ASSERT_TRUE(valLog.find("RejectReturnParen") != std::string::npos &&
                    valLog.find("RejectReturnExpr") != std::string::npos &&
                    valLog.find("use return_val(x)") != std::string::npos,
                    "[Issue6] return(x) / return x must be rejected with clear error pointing to return_val(x)");
        ASSERT_TRUE(valLog.find("skip_original() cannot be used inside a [Hook] with call_site=true") != std::string::npos,
                    "[Issue6] skip_original() inside call_site=true [Hook] was not rejected at load time");
    }

    // 11b. Test DX11 In-Game Overlay Hook + [UI] Rendering
    {
        HMODULE hD3d11 = LoadLibraryW(L"d3d11.dll");
        ASSERT_TRUE(hD3d11 != nullptr, "Failed loading d3d11.dll for overlay test");
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] DX11 IDXGISwapChain inline hooks installed.", 1, 3000),
                    "Timed out waiting for DX11 inline hook installation");

        using PFN_D3D11Create = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
            const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        auto fnCreate = reinterpret_cast<PFN_D3D11Create>(
            reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
        ASSERT_TRUE(fnCreate != nullptr, "D3D11CreateDeviceAndSwapChain missing");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TMLTestGameDX11";
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"TestGame", WS_OVERLAPPEDWINDOW,
                                    0, 0, 800, 600, nullptr, nullptr, wc.hInstance, nullptr);
        ASSERT_TRUE(hwnd != nullptr, "CreateWindowExW failed for DX11 test");

        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 1;
        sd.BufferDesc.Width = 800;
        sd.BufferDesc.Height = 600;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        IDXGISwapChain* sc = nullptr;
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                              D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        if (FAILED(hr)) {
            hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        }
        ASSERT_TRUE(SUCCEEDED(hr) && sc != nullptr, "D3D11CreateDeviceAndSwapChain failed in test_game");

        {
            void** vt = *reinterpret_cast<void***>(sc);
            HMODULE hSysDxgi = GetModuleHandleW(L"dxgi.dll");
            HMODULE presentMod = nullptr;
            HMODULE resizeMod = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(vt[8]), &presentMod);
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(vt[13]), &resizeMod);
            ASSERT_TRUE(hSysDxgi != nullptr && presentMod == hSysDxgi && resizeMod == hSysDxgi,
                        "DX11 IDXGISwapChain vtable slots must remain inside dxgi.dll (inline hook, not vtable patch)");
            const uint8_t* pBytes = reinterpret_cast<const uint8_t*>(vt[8]);
            const bool isInlineE9 = (pBytes[0] == 0xE9) || (pBytes[0] == 0xEB && pBytes[1] == 0xF9 && pBytes[-5] == 0xE9);
            ASSERT_TRUE(isInlineE9, "IDXGISwapChain::Present was not inline-detoured with E9");
        }

        for (int f = 0; f < 10; ++f) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (f == 2) {
                SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(620, 380));
                SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(620, 380));
                SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(620, 380));
                SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, -WHEEL_DELTA), MAKELPARAM(620, 380));
            } else if (f == 4) {
                // Toggle menu hidden with F10, render hidden frame, then re-open with F10
                SendMessageW(hwnd, WM_KEYDOWN, VK_F10, 0);
                SendMessageW(hwnd, WM_KEYUP, VK_F10, 0);
            } else if (f == 6) {
                SendMessageW(hwnd, WM_KEYDOWN, VK_F10, 0);
                SendMessageW(hwnd, WM_KEYUP, VK_F10, 0);
            }
            sc->Present(0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }

        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] Initialized DX11 in-game overlay", 1, 2000),
                    "DX11 overlay did not initialize");
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] First overlay frame rendered (DX11).", 1, 2000),
                    "DX11 overlay did not render first frame");
        ASSERT_TRUE(WaitForLogContains(logPath, "VM helper test: OK_yes", 1, 2000),
                    "New VM helpers (buf/write_hex/memcpy/memcmp/select/pick) failed");

        sc->Release();
        ctx->Release();
        dev->Release();

        // Test DX11 swap chain / device recreation rebinding
        sd.BufferDesc.Width = 640;
        sd.BufferDesc.Height = 480;
        IDXGISwapChain* sc2 = nullptr;
        ID3D11Device* dev2 = nullptr;
        ID3D11DeviceContext* ctx2 = nullptr;
        hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &sd, &sc2, &dev2, &fl, &ctx2);
        if (FAILED(hr)) {
            hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &sc2, &dev2, &fl, &ctx2);
        }
        ASSERT_TRUE(SUCCEEDED(hr) && sc2 != nullptr, "Second D3D11CreateDeviceAndSwapChain failed");
        for (int f = 0; f < 2; ++f) {
            sc2->Present(0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] Reinitialized DX11 overlay on new device/swap chain (640x480).", 1, 2000),
                    "DX11 overlay did not reinitialize on new device/swap chain");
        HRESULT rhr = sc2->ResizeBuffers(0, 720, 540, DXGI_FORMAT_UNKNOWN, 0);
        ASSERT_TRUE(SUCCEEDED(rhr), "ResizeBuffers on rebound DX11 swap chain failed");
        sc2->Present(0, 0);
        sc2->Release();
        ctx2->Release();
        dev2->Release();

        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    // 11c. Filesystem, string helpers, and multi-channel streaming audio tests
    {
        uint32_t fsFlags[16] = {};
        char fsStr[128] = {};
        ASSERT_TRUE(Test_FsStringProbe(fsFlags, fsStr, sizeof(fsStr)) == 1,
                    "[FS/Str] Test_FsStringProbe hook did not return 1");
        ASSERT_TRUE(fsFlags[0] == 1, "[FS] file_exists({mod_dir} wav) failed");
        ASSERT_TRUE(fsFlags[1] == 1, "[FS] file_exists(relative flac) failed");
        ASSERT_TRUE(fsFlags[2] == 0, "[FS] file_exists(missing) returned non-zero");
        ASSERT_TRUE(fsFlags[3] == 4, "[FS] dir_count(all audio exts) expected 4");
        ASSERT_TRUE(fsFlags[4] == 2, "[FS] dir_count(wav case-insensitive) expected 2");
        ASSERT_TRUE(fsFlags[5] == 0, "[FS] dir_count(missing dir) expected 0");
        ASSERT_TRUE(fsFlags[6] == 1, "[FS] dir_entry(0) != 01_alpha.wav");
        ASSERT_TRUE(fsFlags[7] == 1, "[FS] dir_entry(1) != 02_Beta.flac");
        ASSERT_TRUE(fsFlags[8] == 1, "[FS] dir_entry(2) != 03_gamma.WAV");
        ASSERT_TRUE(fsFlags[9] == 1, "[FS] dir_entry(3) != 04_delta.ogg");
        ASSERT_TRUE(fsFlags[10] == 1, "[FS] dir_entry(4 out-of-bounds) != empty");
        ASSERT_TRUE(fsFlags[11] == 1, "[FS] dir_entry(-1) != empty");
        ASSERT_TRUE(fsFlags[12] == 1, "[FS] dir_entry(missing dir) != empty");
        ASSERT_TRUE(fsFlags[13] == 1, "[Str] str_concat / str_fmt / {mod_dir} / += check failed");
        ASSERT_TRUE(std::strcmp(fsStr, "audio/01_alpha.wav") == 0,
                    "[Str] str_fmt output string mismatch");

        // Audio failure cases: missing file, unsupported .txt, invalid channel -1 / 8
        ASSERT_TRUE(Test_AudioOp(1, 0, "{mod_dir}\\mods\\audio\\missing.wav", 0, 0, 1000, -1, -1) == 0,
                    "[Audio] missing file should return 0");
        ASSERT_TRUE(Test_AudioOp(1, 0, "{mod_dir}\\mods\\audio\\readme.txt", 0, 0, 1000, -1, -1) == 0,
                    "[Audio] unsupported .txt should return 0");
        ASSERT_TRUE(Test_AudioOp(1, -1, "{mod_dir}\\mods\\audio\\01_alpha.wav", 0, 0, 1000, -1, -1) == 0,
                    "[Audio] channel -1 should return 0");
        ASSERT_TRUE(Test_AudioOp(1, 8, "{mod_dir}\\mods\\audio\\01_alpha.wav", 0, 0, 1000, -1, -1) == 0,
                    "[Audio] channel 8 should return 0");

        // Non-looping WAV: starts playing, ends naturally (audio_is_playing drops to 0)
        ASSERT_TRUE(Test_AudioOp(1, 0, "{mod_dir}\\mods\\audio\\01_alpha.wav", 0, 0, 500, -1, -1) == 1,
                    "[Audio] play 01_alpha.wav failed");
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 1,
                    "[Audio] ch 0 should report playing immediately after play");
        bool endedNaturally = false;
        for (int ms = 0; ms < 3000; ms += 25) {
            if (Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 0) {
                endedNaturally = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        ASSERT_TRUE(endedNaturally, "[Audio] non-looping WAV did not finish playing naturally");

        // Looping FLAC with LOOPSTART/LOOPLENGTH metadata tags on ch 0
        ASSERT_TRUE(Test_AudioOp(1, 0, "mods\\audio\\02_Beta.flac", 1, 10, 500, -1, -1) == 1,
                    "[Audio] play 02_Beta.flac (loop + tags) failed");
        // Looping WAV with explicit loop_start_ms=20, loop_end_ms=80 on ch 1
        ASSERT_TRUE(Test_AudioOp(1, 1, "{mod_dir}\\mods\\audio\\03_gamma.WAV", 1, 0, 500, 20, 80) == 1,
                    "[Audio] play 03_gamma.WAV (explicit loop_start_ms/loop_end_ms) failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 1,
                    "[Audio] looping FLAC ch 0 stopped prematurely");
        ASSERT_TRUE(Test_AudioOp(6, 1, "", 0, 0, 0, 0, 0) == 1,
                    "[Audio] looping WAV ch 1 stopped prematurely");

        // Multi-channel independence: pause ch 0 while ch 1 stays playing, then resume ch 0
        ASSERT_TRUE(Test_AudioOp(3, 0, "", 0, 0, 0, 0, 0) == 1, "[Audio] pause ch 0 failed");
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 0, "[Audio] paused ch 0 should report 0");
        ASSERT_TRUE(Test_AudioOp(6, 1, "", 0, 0, 0, 0, 0) == 1, "[Audio] ch 1 must keep playing while ch 0 paused");
        ASSERT_TRUE(Test_AudioOp(4, 0, "", 20, 0, 0, 0, 0) == 1, "[Audio] resume ch 0 failed");
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 1, "[Audio] resumed ch 0 should report 1");

        // Volume sanity clamp calls (99.0 -> clamped to 3.0, -5.0 -> clamped to 0.0)
        ASSERT_TRUE(Test_AudioOp(5, 1, "", 99000, 20, 0, 0, 0) == 1, "[Audio] set_volume(99.0) failed");
        ASSERT_TRUE(Test_AudioOp(5, 1, "", -5000, 0, 0, 0, 0) == 1, "[Audio] set_volume(-5.0) failed");

        // Fade-out stop on ch 0, immediate stop on ch 1
        ASSERT_TRUE(Test_AudioOp(2, 0, "", 60, 0, 0, 0, 0) == 1, "[Audio] stop(ch0, 60ms) failed");
        ASSERT_TRUE(Test_AudioOp(2, 1, "", 0, 0, 0, 0, 0) == 1, "[Audio] stop(ch1, 0ms) failed");
        ASSERT_TRUE(Test_AudioOp(6, 1, "", 0, 0, 0, 0, 0) == 0, "[Audio] ch 1 should be stopped immediately");
        bool ch0Stopped = false;
        for (int ms = 0; ms < 2000; ms += 20) {
            if (Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 0) {
                ch0Stopped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        ASSERT_TRUE(ch0Stopped, "[Audio] ch 0 did not finish fade-out stop");

        // Non-looping Ogg Vorbis I playback (clean-room decoder): starts playing and finishes naturally
        ASSERT_TRUE(Test_AudioOp(1, 0, "{mod_dir}\\mods\\audio\\04_delta.ogg", 0, 0, 500, -1, -1) == 1,
                    "[Audio] play 04_delta.ogg (non-loop) failed");
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 1,
                    "[Audio] ch 0 should report playing immediately after Ogg play");
        bool oggEnded = false;
        for (int ms = 0; ms < 3000; ms += 25) {
            if (Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 0) {
                oggEnded = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        ASSERT_TRUE(oggEnded, "[Audio] non-looping Ogg Vorbis clip did not finish playing naturally");

        // Looping Ogg Vorbis I playback honoring LOOPSTART=256/LOOPLENGTH=1024 metadata tags
        ASSERT_TRUE(Test_AudioOp(1, 2, "mods\\audio\\04_delta.ogg", 1, 10, 500, -1, -1) == 1,
                    "[Audio] play 04_delta.ogg (loop + tags) failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        ASSERT_TRUE(Test_AudioOp(6, 2, "", 0, 0, 0, 0, 0) == 1,
                    "[Audio] looping Ogg Vorbis ch 2 stopped prematurely");
        ASSERT_TRUE(Test_AudioOp(3, 2, "", 0, 0, 0, 0, 0) == 1, "[Audio] pause Ogg ch 2 failed");
        ASSERT_TRUE(Test_AudioOp(6, 2, "", 0, 0, 0, 0, 0) == 0, "[Audio] paused Ogg ch 2 should report 0");
        ASSERT_TRUE(Test_AudioOp(4, 2, "", 10, 0, 0, 0, 0) == 1, "[Audio] resume Ogg ch 2 failed");
        ASSERT_TRUE(Test_AudioOp(6, 2, "", 0, 0, 0, 0, 0) == 1, "[Audio] resumed Ogg ch 2 should report 1");
        ASSERT_TRUE(Test_AudioOp(2, 2, "", 0, 0, 0, 0, 0) == 1, "[Audio] stop Ogg ch 2 failed");
        ASSERT_TRUE(Test_AudioOp(6, 2, "", 0, 0, 0, 0, 0) == 0, "[Audio] stopped Ogg ch 2 should report 0");

        // Start looping 01_alpha.wav right before Step 12 hot-reload to verify automatic stop + handle release
        ASSERT_TRUE(Test_AudioOp(1, 0, "{mod_dir}\\mods\\audio\\01_alpha.wav", 1, 0, 200, -1, -1) == 1,
                    "[Audio] failed starting ch 0 prior to hot-reload test");
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 1,
                    "[Audio] ch 0 not playing prior to hot-reload test");
        std::printf("[PASS] FS, String, and Audio streaming tests succeeded!\n");
    }

    // 12. Test Live Hot-Reload (AutoReloadOnSave=1):
    // Rewrite 01_suite.txt: remove ItemCap patch (should revert to 20!) and change $ExpMultiplier to 5.0
    {
        std::string origMod = ReadWholeFile(modPath);
        ASSERT_TRUE(!origMod.empty(), "Failed reading 01_suite.txt for hot-reload test");
        std::string updated = origMod;
        size_t posMult = updated.find("$ExpMultiplier = 2.0");
        ASSERT_TRUE(posMult != std::string::npos, "Could not find $ExpMultiplier = 2.0");
        updated.replace(posMult, std::strlen("$ExpMultiplier = 2.0"), "$ExpMultiplier = 5.0");

        size_t posPatch = updated.find("$EnableItemPatch = 1");
        ASSERT_TRUE(posPatch != std::string::npos, "Could not find $EnableItemPatch = 1");
        updated.replace(posPatch, std::strlen("$EnableItemPatch = 1"), "$EnableItemPatch = 0");

        std::ofstream ofs(modPath, std::ios::binary | std::ios::trunc);
        ofs.write(updated.data(), static_cast<std::streamsize>(updated.size()));
        ofs.close();

        ASSERT_TRUE(WaitForLogContains(logPath, "Hot-reload complete:", 1, 5000),
                    "Timed out waiting for AutoReloadOnSave hot-reload");

        // Verify hot-reload stopped active audio and released the WAV file handle
        ASSERT_TRUE(Test_AudioOp(6, 0, "", 0, 0, 0, 0, 0) == 0,
                    "[Audio] Hot-reload did not stop active channel 0");
        HANDLE hExclusive = CreateFileW(
            (exeDir + L"mods\\audio\\01_alpha.wav").c_str(),
            GENERIC_WRITE,
            0, // exclusive access fails if decoder kept handle open
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        ASSERT_TRUE(hExclusive != INVALID_HANDLE_VALUE,
                    "[Audio] Hot-reload did not release file handle for 01_alpha.wav");
        CloseHandle(hExclusive);

        // ItemCap patch was disabled -> reverted back to 20!
        ASSERT_TRUE(fnGetCap() == 20, "Hot-reload did not revert disabled [Patch] back to 20");

        // $ExpMultiplier=5.0 -> (100*5)+1 + 15 = 516
        uint32_t exp2 = Test_CalcExp(&g_player, 100);
        ASSERT_TRUE(exp2 == 516, "Hot-reload did not update $ExpMultiplier to 5.0");
    }

    // 13. Phase 2 regression tests: Win32 Fiber on_leave (BUG-1) + Concurrent 500x Hot-Reload & Bounded Cave Memory (BUG-2, BUG-8)
    {
        bool fiberOk = true;
        std::thread fiberThread([&]() {
            FiberPairState st{};
            st.mainFiber = ConvertThreadToFiber(nullptr);
            if (!st.mainFiber) { fiberOk = false; return; }
            st.fiberA = CreateFiber(0, FiberAProc, &st);
            st.fiberB = CreateFiber(0, FiberBProc, &st);
            if (!st.fiberA || !st.fiberB) { fiberOk = false; return; }
            for (int i = 0; i < 20; ++i) {
                st.resA = 0;
                st.resB = 0;
                SwitchToFiber(st.fiberA);
                if (st.resA != 184u || st.resB != 256u) {
                    fiberOk = false;
                    break;
                }
            }
            DeleteFiber(st.fiberA);
            DeleteFiber(st.fiberB);
            ConvertFiberToThread();
        });
        fiberThread.join();
        ASSERT_TRUE(fiberOk, "[BUG-1] Win32 fiber on_leave shadow stack test failed");

        size_t beforeExecRwBytes = MeasureNearExecRwBytes();
        size_t baseReloads = CountLogOccurrences(logPath, "Hot-reload complete:");

        std::atomic<bool> stopHammer{false};
        std::atomic<uint64_t> stressCalls{0};
        std::atomic<uint64_t> stressErrors{0};
        auto hammerFn = [&](uint32_t seed) {
            uint32_t k = seed;
            while (!stopHammer.load(std::memory_order_acquire)) {
                uint32_t got = Test_StressTarget(k);
                if (got != k + 1u && got != k + 3u) {
                    stressErrors.fetch_add(1, std::memory_order_relaxed);
                }
                stressCalls.fetch_add(1, std::memory_order_relaxed);
                ++k;
            }
        };
        std::thread hammer1(hammerFn, 1u);
        std::thread hammer2(hammerFn, 0x100000u);

        constexpr size_t kReloadCount = 500;
        for (size_t r = 1; r <= kReloadCount; ++r) {
            Test_RequestReloadNow();
            ASSERT_TRUE(WaitForLogContains(logPath, "Hot-reload complete:", baseReloads + r, 45000),
                        "[BUG-2] Timed out waiting for concurrent hot-reload");
        }

        stopHammer.store(true, std::memory_order_release);
        hammer1.join();
        hammer2.join();

        if (stressCalls.load() <= 1000 || stressErrors.load() != 0) {
            std::fprintf(stderr, "[BUG-2] stressCalls=%llu stressErrors=%llu\n",
                         static_cast<unsigned long long>(stressCalls.load()),
                         static_cast<unsigned long long>(stressErrors.load()));
        }
        ASSERT_TRUE(stressCalls.load() > 1000 && stressErrors.load() == 0,
                    "[BUG-2] Concurrent hook/reload stress test saw errors or insufficient calls");

        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        size_t afterExecRwBytes = MeasureNearExecRwBytes();
        ASSERT_TRUE(afterExecRwBytes <= beforeExecRwBytes + 256u * 1024u,
                    "[BUG-8] Executable cave memory grew unboundedly across 500 hot-reloads");
    }

    // 14. Phase 3 regression tests & benchmark (BUG-4, LIM-1, LIM-2, LIM-3)
    {
        // BUG-4: filter correctness + 1,000,000-call filter fast-reject benchmark
        ASSERT_TRUE(Test_BenchTarget(1, 10) == 10, "[BUG-4] filter non-match modified argument");
        ASSERT_TRUE(Test_BenchTarget(999, 10) == 787, "[BUG-4] filter match did not run on_enter");

        volatile int32_t benchId = 1;
        volatile int32_t benchVal = 5;
        volatile int64_t benchSum = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 1000000; ++i) {
            benchSum += Test_BenchTarget(benchId, benchVal);
        }
        auto t1 = std::chrono::steady_clock::now();
        double filterMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::printf("[BENCH] 1,000,000 filtered hook calls: %.2f ms (sum=%lld)\n",
                    filterMs, static_cast<long long>(benchSum));
        ASSERT_TRUE(benchSum == 5000000LL, "[BUG-4] 1M filtered calls produced wrong result");
        ASSERT_TRUE(filterMs < 1000.0, "[BUG-4] 1M filtered hook calls exceeded 1000 ms (<1us/call target)");

        // Unfiltered hot VM path benchmark (100,000 calls reading bound $HotBonus)
        volatile int32_t hotIn = 3;
        volatile int64_t hotSum = 0;
        auto h0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 100000; ++i) {
            hotSum += Test_HotVmTarget(hotIn); // (3 + 7) * 2 = 20
        }
        auto h1 = std::chrono::steady_clock::now();
        double hotMs = std::chrono::duration<double, std::milli>(h1 - h0).count();
        std::printf("[BENCH] 100,000 unfiltered VM hook calls: %.2f ms (sum=%lld)\n",
                    hotMs, static_cast<long long>(hotSum));
        ASSERT_TRUE(hotSum == 2000000LL, "[BUG-4] 100k hot VM hook calls produced wrong result");

        // LIM-1 + LIM-3: live &$LiveScale, @data:TestFlags, @buf:30, and assembler constant expressions without reload
        using FnRetInt32 = uint32_t(__cdecl*)();
        auto fnLiveData = reinterpret_cast<FnRetInt32>(reinterpret_cast<void*>(Stub_LiveDataTest));
        auto fnTogglePatch = reinterpret_cast<FnRetInt32>(reinterpret_cast<void*>(Stub_TogglePatch));
        auto fnToggleCave = reinterpret_cast<FnRetInt32>(reinterpret_cast<void*>(Stub_ToggleCave));

        // Initial: $LiveScale=3 + @data:TestFlags=10 + @buf:30=0 + ($StatCap-32760)=7 + ((1<<3)+2)=10 => 30
        uint32_t v0 = fnLiveData();
        ASSERT_TRUE(v0 == 30u, "[LIM-1/LIM-3] Initial live data + asm expr codecave result mismatch");

        // Mutate $LiveScale=20, @data:TestFlags=40, @buf:30=5 WITHOUT reload -> expect 20+40+5+17 = 82
        Test_MutatePhase3Vars(20, 40, 5);
        uint32_t v1 = fnLiveData();
        ASSERT_TRUE(v1 == 82u, "[LIM-1] Live &$Var / @data: / @buf: mutation not reflected immediately");

        // LIM-2: enabled_if live toggling on [Patch], [Codecave], and [Hook]
        volatile int32_t toggleArg = 5;
        ASSERT_TRUE(fnTogglePatch() == 0x22222222u, "[LIM-2] Initial [Patch] enabled_if=0 should not apply");
        ASSERT_TRUE(fnToggleCave() == 0x33333333u, "[LIM-2] Initial [Codecave] enabled_if=0 should not apply");
        ASSERT_TRUE(Test_ToggleHook(toggleArg) == 18, "[LIM-2] Initial [Hook] enabled_if=0 should not apply");

        Test_SetLiveToggle(1);
        bool allOn = false;
        uint32_t lastP = 0, lastC = 0;
        int32_t lastH = 0;
        for (int waitMs = 0; waitMs < 500; waitMs += 10) {
            lastP = fnTogglePatch();
            lastC = fnToggleCave();
            lastH = Test_ToggleHook(toggleArg);
            if (lastP == 0x77777777u && lastC == 0x88888888u && lastH == 1018) {
                allOn = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!allOn) {
            std::fprintf(stderr, "[LIM-2] ON mismatch: patch=0x%08X cave=0x%08X hook=%d\n", lastP, lastC, lastH);
        }
        ASSERT_TRUE(allOn, "[LIM-2] Live toggle ON failed for [Patch]/[Codecave]/[Hook]");

        Test_SetLiveToggle(0);
        bool allOff = false;
        for (int waitMs = 0; waitMs < 500; waitMs += 10) {
            lastP = fnTogglePatch();
            lastC = fnToggleCave();
            lastH = Test_ToggleHook(toggleArg);
            if (lastP == 0x22222222u && lastC == 0x33333333u && lastH == 18) {
                allOff = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!allOff) {
            std::fprintf(stderr, "[LIM-2] OFF mismatch: patch=0x%08X cave=0x%08X hook=%d\n", lastP, lastC, lastH);
        }
        ASSERT_TRUE(allOff, "[LIM-2] Live toggle OFF revert failed for [Patch]/[Codecave]/[Hook]");
    }

    // Start an active looping audio channel right before exit to verify loader-lock-safe teardown
    ASSERT_TRUE(Test_AudioOp(1, 0, "{mod_dir}\\mods\\audio\\02_Beta.flac", 1, 0, 100, -1, -1) == 1,
                "[Audio] Failed starting channel 0 before shutdown check");
    std::printf("[PASS] All TxtModLoader tests succeeded!\n");
    return 0;
}
