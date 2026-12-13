#include "logger.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>

namespace tml::logger {

namespace {

std::mutex g_logMutex;
std::atomic<int> g_logLevel{1};
bool g_initialized = false;
bool g_consoleAllocated = false;
bool g_consoleVisible = false;
PVOID g_vehHandle = nullptr;
LPTOP_LEVEL_EXCEPTION_FILTER g_prevUef = nullptr;
bool g_uefInstalled = false;
std::atomic<int> g_crashCount{0};

std::wstring g_dllDir;
std::wstring g_dllPath;
std::wstring g_dllName;
std::wstring g_exeDir;
std::wstring g_exeName;
std::wstring g_logPath;
std::deque<std::string> g_recentLines;
constexpr size_t kMaxRecentLines = 300;

void ResolvePaths(HMODULE selfModule) {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(selfModule, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        g_dllPath.assign(buf, len);
        size_t slash = g_dllPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            g_dllDir = g_dllPath.substr(0, slash + 1);
            g_dllName = g_dllPath.substr(slash + 1);
        } else {
            g_dllName = g_dllPath;
        }
    }
    if (g_dllDir.empty()) {
        wchar_t cur[MAX_PATH] = {};
        DWORD clen = GetCurrentDirectoryW(MAX_PATH, cur);
        if (clen > 0 && clen < MAX_PATH) {
            g_dllDir.assign(cur, clen);
            if (g_dllDir.back() != L'\\') g_dllDir.push_back(L'\\');
        }
    }

    wchar_t exeBuf[MAX_PATH] = {};
    DWORD elen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (elen > 0 && elen < MAX_PATH) {
        std::wstring ep(exeBuf, elen);
        size_t slash = ep.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            g_exeDir = ep.substr(0, slash + 1);
            g_exeName = ep.substr(slash + 1);
        } else {
            g_exeName = ep;
        }
    }

    g_logPath = g_dllDir + L"modloader.log";
}

void AppendFileLocked(const std::string& fullLine) {
    if (g_logPath.empty()) {
        return;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        HANDLE h = CreateFileW(
            g_logPath.c_str(),
            FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, fullLine.data(), static_cast<DWORD>(fullLine.size()), &written, nullptr);
            CloseHandle(h);
            break;
        }
        if (GetLastError() != ERROR_SHARING_VIOLATION) break;
        Sleep(1);
    }
}

void WriteLineLocked(const char* prefix, const char* msg) {
    LastErrorGuard lastErrGuard;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char header[96];
    _snprintf_s(
        header,
        sizeof(header),
        _TRUNCATE,
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [TID:%04lX] [%s] ",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond,
        st.wMilliseconds,
        GetCurrentThreadId(),
        prefix);

    std::string fullText = std::string(header) + msg;
    if (g_recentLines.size() >= kMaxRecentLines) {
        g_recentLines.pop_front();
    }
    g_recentLines.push_back(fullText);

    if (!g_logPath.empty()) {
        AppendFileLocked(fullText + "\n");
    }

    if (g_consoleAllocated && g_consoleVisible) {
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut && hOut != INVALID_HANDLE_VALUE) {
            std::string line = std::string(header) + msg + "\r\n";
            DWORD written = 0;
            WriteFile(hOut, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        }
    }
}

void FormatAddressWithModule(const void* addr, char* outBuf, size_t outSize) {
    if (!addr) {
        _snprintf_s(outBuf, outSize, _TRUNCATE, "0x0");
        return;
    }
    uintptr_t ip = reinterpret_cast<uintptr_t>(addr);
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr),
            &mod) &&
        mod) {
        wchar_t wpath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(mod, wpath, MAX_PATH);
        std::string base = "<unknown>";
        if (len > 0 && len < MAX_PATH) {
            base = BaseNameUtf8(WideToUtf8(std::wstring(wpath, len)));
        }
        uintptr_t modBase = reinterpret_cast<uintptr_t>(mod);
        _snprintf_s(
            outBuf,
            outSize,
            _TRUNCATE,
            "%s+0x%llX (0x%llX)",
            base.c_str(),
            static_cast<unsigned long long>(ip - modBase),
            static_cast<unsigned long long>(ip));
        return;
    }
    _snprintf_s(outBuf, outSize, _TRUNCATE, "0x%llX", static_cast<unsigned long long>(ip));
}

const char* ExceptionName(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
        case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
        default: return "EXCEPTION";
    }
}

// ---------------------------------------------------------------------------
// Crash reporting
//
// The report is produced from a copy of the faulting CONTEXT, not from the
// handler's own stack, so the log shows the real call chain instead of
// "handler -> ntdll dispatcher" frames.  For EXCEPTION_STACK_OVERFLOW the
// faulting thread has almost no stack left, so the work is handed to a
// short-lived helper thread while the faulting thread blocks; its stack
// memory remains valid and readable from the helper.
// ---------------------------------------------------------------------------
struct CrashRequest {
    EXCEPTION_RECORD rec;
    CONTEXT ctx;
    DWORD tid;
    uintptr_t stackLow;   // NT_TIB::StackLimit of the faulting thread/fiber
    uintptr_t stackHigh;  // NT_TIB::StackBase
};

CrashRequest g_crashReq{};
SRWLOCK g_crashReqLock = SRWLOCK_INIT;

struct ModRange {
    uintptr_t base;
    uintptr_t end;
};

using PFN_K32EnumProcessModules = BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD);
struct K32ModuleInfo { LPVOID base; DWORD size; LPVOID entry; };
using PFN_K32GetModuleInformation = BOOL(WINAPI*)(HANDLE, HMODULE, K32ModuleInfo*, DWORD);

size_t CollectModuleRanges(ModRange* out, size_t cap) {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return 0;
    auto fnEnum = reinterpret_cast<PFN_K32EnumProcessModules>(
        reinterpret_cast<void*>(GetProcAddress(k32, "K32EnumProcessModules")));
    auto fnInfo = reinterpret_cast<PFN_K32GetModuleInformation>(
        reinterpret_cast<void*>(GetProcAddress(k32, "K32GetModuleInformation")));
    if (!fnEnum || !fnInfo) return 0;

    static HMODULE s_mods[1024];
    DWORD needed = 0;
    if (!fnEnum(GetCurrentProcess(), s_mods, sizeof(s_mods), &needed)) return 0;
    size_t count = std::min<size_t>(needed / sizeof(HMODULE), 1024);
    size_t n = 0;
    for (size_t i = 0; i < count && n < cap; ++i) {
        K32ModuleInfo mi{};
        if (fnInfo(GetCurrentProcess(), s_mods[i], &mi, sizeof(mi)) && mi.base && mi.size) {
            out[n].base = reinterpret_cast<uintptr_t>(mi.base);
            out[n].end = out[n].base + mi.size;
            ++n;
        }
    }
    std::sort(out, out + n, [](const ModRange& a, const ModRange& b) { return a.base < b.base; });
    return n;
}

bool InModules(const ModRange* mods, size_t n, uintptr_t v) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v < mods[mid].base) hi = mid;
        else if (v >= mods[mid].end) lo = mid + 1;
        else return true;
    }
    return false;
}

bool SafeCopy(void* dst, uintptr_t src, size_t len) {
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(src), len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// True if the bytes immediately before `ra` decode as a CALL instruction,
// i.e. `ra` is plausibly a return address.
bool LooksLikeReturnAddress(uintptr_t ra) {
    if (ra < 0x10000) return false;
    uint8_t b[8] = {};
    if (!SafeCopy(b, ra - 8, 8)) return false;
    // b[8 - k] is the byte at ra - k
    if (b[3] == 0xE8) return true;  // call rel32
    for (int len = 2; len <= 7; ++len) {
        const int p = 8 - len;
        if (b[p] != 0xFF) continue;
        const uint8_t modrm = b[p + 1];
        if (((modrm >> 3) & 7) != 2) continue;  // FF /2 = call r/m
        const int mod = modrm >> 6;
        const int rm = modrm & 7;
        int ilen = 2;
        if (mod != 3 && rm == 4) ++ilen;  // SIB
        if (mod == 1) ilen += 1;
        else if (mod == 2) ilen += 4;
        else if (mod == 0 && rm == 5) ilen += 4;  // [rip+disp32] / [disp32]
        else if (mod == 0 && rm == 4 && p + 2 < 8 && (b[p + 2] & 7) == 5) ilen += 4;
        if (ilen == len) return true;
    }
    return false;
}

#ifdef TML_X64
// Unwinds the faulting thread from its CONTEXT using the PE unwind tables.
size_t UnwindFromContext(const CONTEXT& start, uintptr_t stackLow, uintptr_t stackHigh,
                         uintptr_t* out, size_t cap) {
    CONTEXT ctx = start;
    size_t n = 0;
    __try {
        while (n < cap && ctx.Rip) {
            out[n++] = static_cast<uintptr_t>(ctx.Rip);
            const DWORD64 prevSp = ctx.Rsp;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
            if (fn) {
                PVOID handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx,
                                 &handlerData, &establisher, nullptr);
            } else {
                // Leaf function or code without unwind info (hook stubs/caves)
                ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                ctx.Rsp += 8;
            }
            if (ctx.Rsp <= prevSp && n > 1) break;  // no forward progress
            if (ctx.Rsp < stackLow || ctx.Rsp >= stackHigh) break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}
#endif

#ifdef TML_X64
// Finds the shortest repeating cycle in a frame list (infinite recursion).
bool FindRecursionCycle(const uintptr_t* f, size_t n, size_t& outStart, size_t& outPeriod, size_t& outRepeats) {
    for (size_t k = 0; k < std::min<size_t>(n, 96); ++k) {
        for (size_t p = 1; p <= 48; ++p) {
            if (k + 3 * p > n) break;
            bool match = true;
            for (size_t i = k; i < k + 2 * p; ++i) {
                if (f[i] != f[i + p]) { match = false; break; }
            }
            if (!match) continue;
            size_t i = k;
            while (i + p < n && f[i] == f[i + p]) ++i;
            outStart = k;
            outPeriod = p;
            outRepeats = (i - k) / p + 1;
            return true;
        }
    }
    return false;
}

void LogFrame(const char* label, size_t idx, uintptr_t addr) {
    char fbuf[192] = {};
    FormatAddressWithModule(reinterpret_cast<const void*>(addr), fbuf, sizeof(fbuf));
    LogError("[CRASH]   %s[%u]: %s", label, static_cast<unsigned>(idx), fbuf);
}
#endif

void WriteCrashReport(const CrashRequest& r) {
    const DWORD code = r.rec.ExceptionCode;
    char addrStr[192] = {};
    FormatAddressWithModule(r.rec.ExceptionAddress, addrStr, sizeof(addrStr));
    LogError("[CRASH] %s (0x%08lX) at %s | TID=%lu",
             ExceptionName(code),
             static_cast<unsigned long>(code),
             addrStr,
             static_cast<unsigned long>(r.tid));

    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        r.rec.NumberParameters >= 2) {
        ULONG_PTR rw = r.rec.ExceptionInformation[0];
        ULONG_PTR target = r.rec.ExceptionInformation[1];
        const char* op = (rw == 0) ? "READ" : (rw == 1 ? "WRITE" : (rw == 8 ? "DEP" : "OP"));
        LogError("[CRASH]   %s FaultAddr=0x%llX", op, static_cast<unsigned long long>(target));
    }

    {
        const CONTEXT* c = &r.ctx;
#ifdef TML_X64
        LogError("[CRASH]   RIP=%016llX RSP=%016llX RBP=%016llX RAX=%016llX RBX=%016llX RCX=%016llX RDX=%016llX",
                 static_cast<unsigned long long>(c->Rip),
                 static_cast<unsigned long long>(c->Rsp),
                 static_cast<unsigned long long>(c->Rbp),
                 static_cast<unsigned long long>(c->Rax),
                 static_cast<unsigned long long>(c->Rbx),
                 static_cast<unsigned long long>(c->Rcx),
                 static_cast<unsigned long long>(c->Rdx));
        LogError("[CRASH]   RSI=%016llX RDI=%016llX R8=%016llX R9=%016llX R10=%016llX R11=%016llX",
                 static_cast<unsigned long long>(c->Rsi),
                 static_cast<unsigned long long>(c->Rdi),
                 static_cast<unsigned long long>(c->R8),
                 static_cast<unsigned long long>(c->R9),
                 static_cast<unsigned long long>(c->R10),
                 static_cast<unsigned long long>(c->R11));
#else
        LogError("[CRASH]   EIP=%08lX ESP=%08lX EBP=%08lX EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX",
                 static_cast<unsigned long>(c->Eip),
                 static_cast<unsigned long>(c->Esp),
                 static_cast<unsigned long>(c->Ebp),
                 static_cast<unsigned long>(c->Eax),
                 static_cast<unsigned long>(c->Ebx),
                 static_cast<unsigned long>(c->Ecx),
                 static_cast<unsigned long>(c->Edx),
                 static_cast<unsigned long>(c->Esi),
                 static_cast<unsigned long>(c->Edi));
#endif
    }

#ifdef TML_X64
    const uintptr_t sp = static_cast<uintptr_t>(r.ctx.Rsp);
#else
    const uintptr_t sp = static_cast<uintptr_t>(r.ctx.Esp);
#endif
    // Allow a little slack below StackLimit: after a guard-page hit SP can sit right on it.
    const uintptr_t stackLow = (r.stackLow > 0x20000) ? r.stackLow - 0x10000 : r.stackLow;
    const uintptr_t stackHigh = r.stackHigh;
    const bool stackKnown = stackHigh > stackLow && sp >= stackLow && sp < stackHigh;
    if (stackHigh > sp) {
        LogError("[CRASH]   Stack: base=0x%llX limit=0x%llX SP=0x%llX used=%llu KB",
                 static_cast<unsigned long long>(r.stackHigh),
                 static_cast<unsigned long long>(r.stackLow),
                 static_cast<unsigned long long>(sp),
                 static_cast<unsigned long long>((stackHigh - sp) / 1024));
    }

    // 1) Structured unwind from the faulting context.
#ifdef TML_X64
    {
        static uintptr_t s_frames[8192];
        const size_t n = stackKnown
            ? UnwindFromContext(r.ctx, stackLow, stackHigh, s_frames, 8192)
            : UnwindFromContext(r.ctx, 0, ~static_cast<uintptr_t>(0), s_frames, 64);
        LogError("[CRASH]   Call stack (%u frames unwound):", static_cast<unsigned>(n));
        const size_t head = std::min<size_t>(n, 32);
        for (size_t i = 0; i < head; ++i) LogFrame("frame", i, s_frames[i]);

        size_t cs = 0, cp = 0, cr = 0;
        if (FindRecursionCycle(s_frames, n, cs, cp, cr) && cr >= 3) {
            LogError("[CRASH]   RECURSION: %u-frame cycle repeated %u times (from frame %u):",
                     static_cast<unsigned>(cp), static_cast<unsigned>(cr), static_cast<unsigned>(cs));
            for (size_t i = 0; i < cp; ++i) LogFrame("cycle", i, s_frames[cs + i]);
        }
        if (n > head) {
            const size_t tailStart = std::max<size_t>(head, n - 16);
            if (tailStart > head) {
                LogError("[CRASH]   ... %u frames omitted ...", static_cast<unsigned>(tailStart - head));
            }
            for (size_t i = tailStart; i < n; ++i) LogFrame("frame", i, s_frames[i]);
        }
    }
#endif

    // 2) Raw stack scan: every value on the stack that looks like a return
    //    address, ranked by frequency.  Works even when unwinding stops at
    //    code without unwind info (hook trampolines, overlay stubs), and makes
    //    the participants of a recursion loop obvious.
    if (!stackKnown) return;
    static ModRange s_mods[1024];
    const size_t modCount = CollectModuleRanges(s_mods, 1024);
    if (modCount == 0) return;

    struct Hit { uintptr_t addr; uint32_t count; };
    static Hit s_hits[2048];
    std::memset(s_hits, 0, sizeof(s_hits));
    size_t uniqueHits = 0;
    uint64_t totalHits = 0;

    constexpr uintptr_t kMaxScan = 16u * 1024u * 1024u;
    const uintptr_t scanEnd = (stackHigh - sp > kMaxScan) ? (sp + kMaxScan) : stackHigh;
    static uintptr_t s_chunk[512];
    for (uintptr_t p = sp & ~(sizeof(uintptr_t) - 1); p < scanEnd; p += sizeof(s_chunk)) {
        const size_t bytes = std::min<uintptr_t>(sizeof(s_chunk), scanEnd - p);
        if (!SafeCopy(s_chunk, p, bytes)) continue;
        for (size_t i = 0; i < bytes / sizeof(uintptr_t); ++i) {
            const uintptr_t v = s_chunk[i];
            if (!InModules(s_mods, modCount, v) || !LooksLikeReturnAddress(v)) continue;
            ++totalHits;
            size_t h = (v >> 2) * 2654435761u % 2048;
            for (size_t probe = 0; probe < 2048; ++probe, h = (h + 1) % 2048) {
                if (s_hits[h].addr == v) { ++s_hits[h].count; break; }
                if (s_hits[h].addr == 0) {
                    if (uniqueHits < 1536) { s_hits[h].addr = v; s_hits[h].count = 1; ++uniqueHits; }
                    break;
                }
            }
        }
    }

    Hit top[16] = {};
    for (const Hit& h : s_hits) {
        if (!h.addr) continue;
        for (size_t i = 0; i < 16; ++i) {
            if (h.count > top[i].count) {
                for (size_t j = 15; j > i; --j) top[j] = top[j - 1];
                top[i] = h;
                break;
            }
        }
    }
    LogError("[CRASH]   Stack scan: %llu return-address candidates, %u unique. Most frequent:",
             static_cast<unsigned long long>(totalHits), static_cast<unsigned>(uniqueHits));
    for (size_t i = 0; i < 16 && top[i].addr; ++i) {
        char fbuf[192] = {};
        FormatAddressWithModule(reinterpret_cast<const void*>(top[i].addr), fbuf, sizeof(fbuf));
        LogError("[CRASH]   x%-6u %s", static_cast<unsigned>(top[i].count), fbuf);
    }
}

DWORD WINAPI CrashReportThreadProc(LPVOID) {
    WriteCrashReport(g_crashReq);
    return 0;
}

void HandleCrashException(PEXCEPTION_POINTERS ep) {
    static thread_local bool s_inHandler = false;
    static thread_local const EXCEPTION_RECORD* t_lastRec = nullptr;
    static thread_local DWORD t_lastCode = 0;
    static thread_local const void* t_lastAddr = nullptr;

    if (s_inHandler || !ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return;
    }
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code < 0x80000000u || code == 0x40010006u || code == 0x406D1388u) {
        return;
    }
    if (ep->ExceptionRecord == t_lastRec &&
        code == t_lastCode &&
        ep->ExceptionRecord->ExceptionAddress == t_lastAddr) {
        return;
    }
    if (g_crashCount.fetch_add(1) >= 4) {
        return;
    }
    // Only one report at a time; if another thread is mid-report, skip.
    if (!TryAcquireSRWLockExclusive(&g_crashReqLock)) {
        return;
    }

    s_inHandler = true;
    t_lastRec = ep->ExceptionRecord;
    t_lastCode = code;
    t_lastAddr = ep->ExceptionRecord->ExceptionAddress;

    // Everything below uses static storage only: on a stack overflow the
    // faulting thread has just a few KB of stack left.
    g_crashReq.rec = *ep->ExceptionRecord;
    g_crashReq.ctx = *ep->ContextRecord;
    g_crashReq.tid = GetCurrentThreadId();
    const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    g_crashReq.stackLow = reinterpret_cast<uintptr_t>(tib->StackLimit);
    g_crashReq.stackHigh = reinterpret_cast<uintptr_t>(tib->StackBase);

    if (code == EXCEPTION_STACK_OVERFLOW) {
        HANDLE hThread = CreateThread(nullptr, 256 * 1024, CrashReportThreadProc, nullptr, 0, nullptr);
        if (hThread) {
            // Bounded wait: if the helper cannot run (e.g. loader lock held by
            // the faulting thread), let the crash proceed rather than hang.
            const bool done = (WaitForSingleObject(hThread, 3000) == WAIT_OBJECT_0);
            CloseHandle(hThread);
            if (!done) {
                // Helper may still be reading g_crashReq: keep the lock held.
                s_inHandler = false;
                return;
            }
        }
        // If CreateThread failed on a stack overflow, do NOT call LogError (it
        // uses a 4 KB stack buffer and would recursively fault on the guard page).
    } else {
        WriteCrashReport(g_crashReq);
    }

    s_inHandler = false;
    ReleaseSRWLockExclusive(&g_crashReqLock);
}

LONG CALLBACK CrashContinueHandler(PEXCEPTION_POINTERS ep) {
    HandleCrashException(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI CrashUnhandledFilter(PEXCEPTION_POINTERS ep) {
    HandleCrashException(ep);
    if (g_prevUef) {
        return g_prevUef(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void Init(HMODULE selfModule) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_initialized) return;

    std::vector<std::string> preInitLines(g_recentLines.begin(), g_recentLines.end());
    g_recentLines.clear();

    ResolvePaths(selfModule);

    std::wstring prevLog = g_dllDir + L"modloader.prev.log";
    if (GetFileAttributesW(g_logPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        MoveFileExW(g_logPath.c_str(), prevLog.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    HANDLE hInit = CreateFileW(
        g_logPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hInit != INVALID_HANDLE_VALUE) {
        CloseHandle(hInit);
    }

    g_initialized = true;
    WriteLineLocked("INFO", ("TxtModLoader (" TML_ARCH_STR ") initialized | DLL=" + WideToUtf8(g_dllName) +
                             " | EXE=" + WideToUtf8(g_exeName)).c_str());

    for (const auto& line : preInitLines) {
        if (g_recentLines.size() >= kMaxRecentLines) {
            g_recentLines.pop_front();
        }
        g_recentLines.push_back(line);
        AppendFileLocked(line + "\n");
    }
}

void Shutdown() {
    UninstallCrashHandler();
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_consoleAllocated) {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
        g_consoleVisible = false;
    }
    g_initialized = false;
}

void SetLevel(int level) {
    g_logLevel.store(std::clamp(level, 0, 2));
}

int GetLevel() {
    return g_logLevel.load();
}

const std::wstring& GetDllDir() { return g_dllDir; }
const std::wstring& GetDllPath() { return g_dllPath; }
const std::wstring& GetDllName() { return g_dllName; }
const std::wstring& GetExeDir() { return g_exeDir; }
const std::wstring& GetExeName() { return g_exeName; }
const std::wstring& GetLogPath() { return g_logPath; }

void OpenConsole() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_consoleAllocated) {
        if (!GetConsoleWindow()) {
            AllocConsole();
        }
        SetConsoleTitleW(L"TxtModLoader Debug Console (" _CRT_WIDE(TML_ARCH_STR) L")");
        HWND hwnd = GetConsoleWindow();
        if (hwnd) {
            HMENU hMenu = GetSystemMenu(hwnd, FALSE);
            if (hMenu) {
                DeleteMenu(hMenu, SC_CLOSE, MF_BYCOMMAND);
            }
            ShowWindow(hwnd, SW_SHOW);
        }
        g_consoleAllocated = true;
        g_consoleVisible = true;
    } else {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_SHOW);
        g_consoleVisible = true;
    }
}

void CloseConsole() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_consoleAllocated) {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
        g_consoleVisible = false;
    }
}

bool IsConsoleOpen() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    return g_consoleAllocated && g_consoleVisible;
}

void ToggleConsole() {
    if (IsConsoleOpen()) {
        CloseConsole();
    } else {
        OpenConsole();
    }
}

void InstallCrashHandler() {
    const bool alreadyInstalled = (g_vehHandle != nullptr || g_uefInstalled);
    if (!g_vehHandle) {
        g_vehHandle = AddVectoredContinueHandler(1, CrashContinueHandler);
    }
    if (!g_uefInstalled) {
        g_prevUef = SetUnhandledExceptionFilter(CrashUnhandledFilter);
        g_uefInstalled = true;
    }
    if (!alreadyInstalled) {
        LogInfo("Crash logger: %s", (g_vehHandle || g_uefInstalled) ? "INSTALLED" : "FAILED");
    }
}

void UninstallCrashHandler() {
    if (g_vehHandle) {
        RemoveVectoredContinueHandler(g_vehHandle);
        g_vehHandle = nullptr;
    }
    if (g_uefInstalled) {
        LPTOP_LEVEL_EXCEPTION_FILTER cur = SetUnhandledExceptionFilter(g_prevUef);
        if (cur != CrashUnhandledFilter) {
            SetUnhandledExceptionFilter(cur);
        }
        g_prevUef = nullptr;
        g_uefInstalled = false;
    }
}

static void LogV(Level lvl, const char* tag, const char* fmt, va_list args) {
    if (static_cast<int>(lvl) > g_logLevel.load()) {
        return;
    }
    char buf[4096];
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
    std::lock_guard<std::mutex> lock(g_logMutex);
    WriteLineLocked(tag, buf);
}

void Log(Level lvl, const char* fmt, ...) {
    const char* tag = (lvl == Level::ErrorWarn) ? "WARN" : (lvl == Level::Debug ? "DEBUG" : "INFO");
    va_list args;
    va_start(args, fmt);
    LogV(lvl, tag, fmt, args);
    va_end(args);
}

void LogError(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::ErrorWarn, "ERROR", fmt, args);
    va_end(args);
}

void LogWarn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::ErrorWarn, "WARN", fmt, args);
    va_end(args);
}

void LogInfo(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::Info, "INFO", fmt, args);
    va_end(args);
}

void LogDebug(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::Debug, "DEBUG", fmt, args);
    va_end(args);
}

void LogRawLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    WriteLineLocked("MOD", line.c_str());
}

std::vector<std::string> GetRecentLines() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    return std::vector<std::string>(g_recentLines.begin(), g_recentLines.end());
}

void ClearRecentLines() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_recentLines.clear();
}

} // namespace tml::logger
