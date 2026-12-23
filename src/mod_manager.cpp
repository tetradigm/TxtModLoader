#include "mod_manager.h"
#include "assembler.h"
#include "audio_engine.h"
#include "expr.h"
#include "file_redirect.h"
#include "fs_utils.h"
#include "gui_overlay.h"
#include "logger.h"
#include "memory.h"
#include "ui_model.h"
#include "window_helper.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace tml::mod_manager {

namespace {

namespace fs = std::filesystem;

struct KeyCombo {
    int vk = 0;
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool wasDown = false;
};

struct LoaderConfig {
    bool enabled = true;
    std::wstring modsDir = L"mods";
    std::wstring looseFilesDir = L"mods\\files";
    bool looseFileOverride = true;
    int logLevel = 1;
    bool debugConsole = false;
    KeyCombo hotReloadKey{VK_F5};
    KeyCombo toggleConsoleKey{VK_F9};
    bool requireWindowFocus = true;
    bool autoReloadOnSave = false;
    bool installCrashLogger = true;
    bool traceFileOpens = false;
    std::string traceFileFilter = "*";
    std::vector<std::string> targetExes;
    bool enableGui = true;
    gui::BackendPref guiBackend = gui::BackendPref::Auto;
    KeyCombo toggleGuiKey{VK_F10};
    bool showGuiOnStartup = false;
};

struct TickEntry {
    std::string name;
    uint32_t intervalMs = 100;
    uint64_t lastRunMs = 0;
    vm::Program code;
    mem::SymbolTable symbols;
};

struct HotkeyEntry {
    std::string name;
    KeyCombo key;
    std::string toggleVar;
    bool beep = false;
    vm::Program onPress;
    mem::SymbolTable symbols;
};

struct KvPair {
    std::string key;   // lowercase
    std::string value; // raw trimmed (or multi-line block body)
    size_t lineNum = 0;
};

struct ModSection {
    std::string type; // lowercase: mod, vars, symbol, patch, codecave, hook, trace, tick, hotkey, fileredirect, window
    std::vector<KvPair> entries;
    size_t lineNum = 0;
};

struct ModFileSnapshot {
    std::wstring path;
    FILETIME writeTime{};
    uint64_t size = 0;
};

HMODULE g_selfModule = nullptr;
HANDLE g_workerThread = nullptr;
HANDLE g_reloadEvent = nullptr;
std::atomic<HANDLE> g_wakeEvent{nullptr};
std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_reloadRequested{false};
std::atomic<bool> g_loaderActivated{false};
std::atomic<uint64_t> g_dllLoadSeq{0};
std::atomic<bool> g_hasDeferredWork{false};

std::mutex g_dllNotifMutex;
PVOID g_dllNotifCookie = nullptr;
using PLDR_DLL_NOTIFICATION_FUNCTION = VOID(NTAPI*)(ULONG NotificationReason, LPCVOID NotificationData, PVOID Context);
using PFN_LdrRegisterDllNotification = LONG(NTAPI*)(ULONG Flags, PLDR_DLL_NOTIFICATION_FUNCTION NotificationFunction, PVOID Context, PVOID* Cookie);
using PFN_LdrUnregisterDllNotification = LONG(NTAPI*)(PVOID Cookie);
constexpr ULONG kLdrDllNotificationReasonLoaded = 1;
PFN_LdrUnregisterDllNotification g_pfnLdrUnregisterDllNotification = nullptr;

// Strictly Loader-Lock-safe callback: zero locks, zero allocations, zero logging, zero loader calls.
VOID NTAPI DllNotificationCallback(ULONG reason, LPCVOID /*data*/, PVOID /*context*/) {
    if (reason == kLdrDllNotificationReasonLoaded) {
        g_dllLoadSeq.fetch_add(1, std::memory_order_release);
        if (g_hasDeferredWork.load(std::memory_order_acquire)) {
            HANDLE ev = g_wakeEvent.load(std::memory_order_acquire);
            if (ev) {
                SetEvent(ev);
            }
        }
    }
}

void RegisterDllNotification() {
    std::lock_guard<std::mutex> lock(g_dllNotifMutex);
    if (g_dllNotifCookie) return;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return;
    auto regFn = reinterpret_cast<PFN_LdrRegisterDllNotification>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrRegisterDllNotification")));
    auto unregFn = reinterpret_cast<PFN_LdrUnregisterDllNotification>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrUnregisterDllNotification")));
    if (!regFn || !unregFn) return;
    PVOID cookie = nullptr;
    if (regFn(0, DllNotificationCallback, nullptr, &cookie) == 0 && cookie) {
        g_pfnLdrUnregisterDllNotification = unregFn;
        g_dllNotifCookie = cookie;
    }
}

void UnregisterDllNotification() {
    PVOID cookie = nullptr;
    PFN_LdrUnregisterDllNotification unregFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_dllNotifMutex);
        cookie = g_dllNotifCookie;
        unregFn = g_pfnLdrUnregisterDllNotification;
        g_dllNotifCookie = nullptr;
        g_pfnLdrUnregisterDllNotification = nullptr;
    }
    if (cookie && unregFn) {
        unregFn(cookie);
    }
}

struct NamedDataBlock {
    uintptr_t addr = 0;
    size_t size = 0;
};

struct LivePatchToggle {
    std::string name;
    uintptr_t addr = 0;
    std::vector<uint8_t> origBytes;
    std::vector<uint8_t> patchedBytes;
    vm::CompiledExpr enabledIf;
    std::shared_ptr<mem::SymbolTable> symbols;
    bool currentlyApplied = false;
};

LoaderConfig g_loaderCfg;
vm::VarStore g_vars;
std::mutex g_dataMutex;
std::unordered_map<std::string, NamedDataBlock> g_namedDataBlocks; // persistent across reloads
std::mutex g_runtimeMutex;
struct DeferredMod {
    std::wstring filePath;
    std::string fileLabel;
    std::string modName;
    std::vector<std::string> requiredModules;
    std::vector<ModSection> sections;
    std::shared_ptr<mem::SymbolTable> syms;
};

struct DeferredSection {
    std::string fileLabel;
    std::shared_ptr<mem::SymbolTable> syms;
    std::vector<std::string> requiredModules;
    bool isSymbol = false;
    std::string symName;
    std::string symExpr;
    ModSection sec;
};

std::vector<TickEntry> g_ticks;
std::vector<HotkeyEntry> g_hotkeys;
std::vector<LivePatchToggle> g_livePatchToggles;
std::vector<std::shared_ptr<vm::HookRuntime>> g_liveToggleHooks;
std::vector<std::shared_ptr<mem::SymbolTable>> g_symbolTables; // kept alive for hooks/ticks
std::vector<DeferredMod> g_deferredMods;
std::vector<DeferredSection> g_deferredSections;

uintptr_t ResolveSpecialSymbol(const std::string& rawSym) {
    std::string s = Trim(rawSym);
    if (s.empty()) return 0;
    if (s[0] == '@') s = s.substr(1);
    size_t colon = s.find(':');
    if (colon == std::string::npos) return 0;
    std::string prefix = ToLowerAscii(Trim(s.substr(0, colon)));
    std::string key = Trim(s.substr(colon + 1));
    if (key.empty()) return 0;
    std::string lowKey = ToLowerAscii(key);

    if (prefix == "var") {
        auto* slot = g_vars.GetOrCreateSlot(lowKey);
        return slot ? reinterpret_cast<uintptr_t>(&slot->primary) : 0;
    }
    if (prefix == "var_i64") {
        auto* slot = g_vars.GetOrCreateSlot(lowKey);
        return slot ? reinterpret_cast<uintptr_t>(&slot->iVal) : 0;
    }
    if (prefix == "var_f32") {
        auto* slot = g_vars.GetOrCreateSlot(lowKey);
        return slot ? reinterpret_cast<uintptr_t>(&slot->f32Bits) : 0;
    }
    if (prefix == "var_f64") {
        auto* slot = g_vars.GetOrCreateSlot(lowKey);
        return slot ? reinterpret_cast<uintptr_t>(&slot->f64Bits) : 0;
    }
    if (prefix == "buf") {
        char* end = nullptr;
        int64_t id = _strtoi64(key.c_str(), &end, 0);
        if (end == key.c_str() || *Trim(end).c_str() != '\0') return 0;
        return vm::GetOrAllocNamedBuf(id);
    }
    if (prefix == "data") {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        auto it = g_namedDataBlocks.find(lowKey);
        return (it != g_namedDataBlocks.end()) ? it->second.addr : 0;
    }
    return 0;
}

void EvaluateLiveToggles() {
    struct PendingWrite {
        std::string name;
        uintptr_t addr = 0;
        std::vector<uint8_t> bytes;
        bool enabling = false;
    };
    std::vector<PendingWrite> writes;

    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        for (auto& pt : g_livePatchToggles) {
            vm::ExecEnv env;
            env.vars = &g_vars;
            env.symbols = pt.symbols.get();
            bool wantOn = vm::EvalExpr(pt.enabledIf, env).AsBool();
            if (wantOn != pt.currentlyApplied) {
                pt.currentlyApplied = wantOn;
                PendingWrite pw;
                pw.name = pt.name;
                pw.addr = pt.addr;
                pw.bytes = wantOn ? pt.patchedBytes : pt.origBytes;
                pw.enabling = wantOn;
                writes.push_back(std::move(pw));
            }
        }
        for (auto& rt : g_liveToggleHooks) {
            if (!rt || !rt->active.load(std::memory_order_acquire)) continue;
            vm::ExecEnv env;
            env.vars = &g_vars;
            env.symbols = rt->symbols.get();
            bool wantOn = vm::EvalExpr(rt->enabledIf, env).AsBool();
            bool prev = rt->liveEnabled.exchange(wantOn, std::memory_order_acq_rel);
            if (wantOn != prev) {
                logger::LogInfo("[Toggle] Hook '%s' %s",
                                rt->name.c_str(), wantOn ? "ENABLED" : "DISABLED");
            }
        }
    }

    for (const auto& w : writes) {
        if (!w.bytes.empty()) {
            if (mem::WritePatchBytesDirect(w.addr, w.bytes.data(), w.bytes.size())) {
                logger::LogInfo("[Toggle] '%s' at 0x%llX -> %s",
                                w.name.c_str(),
                                static_cast<unsigned long long>(w.addr),
                                w.enabling ? "ENABLED" : "DISABLED");
            } else {
                logger::LogError("[Toggle] Failed updating '%s' at 0x%llX",
                                 w.name.c_str(), static_cast<unsigned long long>(w.addr));
            }
        }
    }
}

// ============================================================================
// Key Parsing & INI Helpers
// ============================================================================
int ParseVkName(const std::string& token) {
    std::string t = ToLowerAscii(Trim(Unquote(token)));
    if (t.empty()) return 0;
    if (t.size() == 1) {
        char c = t[0];
        if (c >= 'a' && c <= 'z') return 'A' + (c - 'a');
        if (c >= '0' && c <= '9') return c;
        if (c == '`' || c == '~') return VK_OEM_3;
    }
    if (t == "tilde" || t == "grave") return VK_OEM_3;
    if (t[0] == 'f' && t.size() >= 2 && std::isdigit(static_cast<unsigned char>(t[1]))) {
        int fn = std::atoi(t.c_str() + 1);
        if (fn >= 1 && fn <= 24) return VK_F1 + (fn - 1);
    }
    if (t.rfind("numpad", 0) == 0 && t.size() == 7 && std::isdigit(static_cast<unsigned char>(t[6]))) {
        return VK_NUMPAD0 + (t[6] - '0');
    }
    if (t == "insert" || t == "ins") return VK_INSERT;
    if (t == "delete" || t == "del") return VK_DELETE;
    if (t == "home") return VK_HOME;
    if (t == "end") return VK_END;
    if (t == "pageup" || t == "pgup") return VK_PRIOR;
    if (t == "pagedown" || t == "pgdn") return VK_NEXT;
    if (t == "space") return VK_SPACE;
    if (t == "tab") return VK_TAB;
    if (t == "enter" || t == "return") return VK_RETURN;
    if (t == "esc" || t == "escape") return VK_ESCAPE;
    if (t == "backspace") return VK_BACK;
    if (t == "up") return VK_UP;
    if (t == "down") return VK_DOWN;
    if (t == "left") return VK_LEFT;
    if (t == "right") return VK_RIGHT;
    return 0;
}

KeyCombo ParseKeyCombo(const std::string& raw, int defaultVk = 0) {
    KeyCombo kc{};
    kc.vk = defaultVk;
    std::string s = Unquote(raw);
    if (s.empty()) return kc;

    kc.vk = 0;
    std::istringstream iss(s);
    std::string part;
    while (std::getline(iss, part, '+')) {
        std::string l = ToLowerAscii(Trim(part));
        if (l == "ctrl" || l == "control") kc.ctrl = true;
        else if (l == "alt") kc.alt = true;
        else if (l == "shift") kc.shift = true;
        else {
            int vk = ParseVkName(l);
            if (vk != 0) kc.vk = vk;
        }
    }
    return kc;
}

bool PollKeyEdge(KeyCombo& kc, bool requireFocus) {
    if (kc.vk == 0) return false;
    if (requireFocus) {
        HWND fg = GetForegroundWindow();
        if (fg) {
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid != GetCurrentProcessId()) {
                kc.wasDown = false;
                return false;
            }
        }
    }

    bool down = (GetAsyncKeyState(kc.vk) & 0x8000) != 0;
    if (down) {
        bool c = !kc.ctrl || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        bool a = !kc.alt || ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
        bool s = !kc.shift || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        down = c && a && s;
    }

    bool pressed = down && !kc.wasDown;
    kc.wasDown = down;
    return pressed;
}

std::wstring ResolveRelPath(const std::wstring& path) {
    if (path.empty()) return L"";
    bool isAbs = (path.size() >= 2 && path[1] == L':') || path.rfind(L"\\\\", 0) == 0;
    if (isAbs) return path;
    return logger::GetDllDir() + path;
}

std::string ReadIniStr(const std::wstring& iniPath, const wchar_t* key, const char* defVal) {
    wchar_t buf[1024] = {};
    std::wstring defW = Utf8ToWide(defVal ? defVal : "");
    GetPrivateProfileStringW(L"Loader", key, defW.c_str(), buf, 1024, iniPath.c_str());
    return Trim(WideToUtf8(buf));
}

LoaderConfig LoadGlobalIni() {
    LoaderConfig cfg;
    std::wstring iniPath = logger::GetDllDir() + L"modloader.ini";
    if (GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        logger::LogInfo("modloader.ini not found; using defaults.");
        return cfg;
    }

    cfg.enabled = GetPrivateProfileIntW(L"Loader", L"Enabled", 1, iniPath.c_str()) != 0;
    std::string modsDir = ReadIniStr(iniPath, L"ModsDir", "mods");
    if (!modsDir.empty()) cfg.modsDir = Utf8ToWide(modsDir);
    std::string looseDir = ReadIniStr(iniPath, L"LooseFilesDir", "mods\\files");
    if (!looseDir.empty()) cfg.looseFilesDir = Utf8ToWide(looseDir);
    cfg.looseFileOverride = GetPrivateProfileIntW(L"Loader", L"LooseFileOverride", 1, iniPath.c_str()) != 0;
    cfg.logLevel = static_cast<int>(GetPrivateProfileIntW(L"Loader", L"LogLevel", 1, iniPath.c_str()));
    cfg.debugConsole = GetPrivateProfileIntW(L"Loader", L"DebugConsole", 0, iniPath.c_str()) != 0;
    cfg.hotReloadKey = ParseKeyCombo(ReadIniStr(iniPath, L"HotReloadKey", "F5"), VK_F5);
    cfg.toggleConsoleKey = ParseKeyCombo(ReadIniStr(iniPath, L"ToggleConsoleKey", "F9"), VK_F9);
    cfg.requireWindowFocus = GetPrivateProfileIntW(L"Loader", L"RequireWindowFocus", 1, iniPath.c_str()) != 0;
    cfg.autoReloadOnSave = GetPrivateProfileIntW(L"Loader", L"AutoReloadOnSave", 0, iniPath.c_str()) != 0;
    cfg.installCrashLogger = GetPrivateProfileIntW(L"Loader", L"InstallCrashLogger", 1, iniPath.c_str()) != 0;
    cfg.traceFileOpens = GetPrivateProfileIntW(L"Loader", L"TraceFileOpens", 0, iniPath.c_str()) != 0;
    cfg.traceFileFilter = ReadIniStr(iniPath, L"TraceFileFilter", "*");
    if (cfg.traceFileFilter.empty()) cfg.traceFileFilter = "*";

    std::string targetExeStr = ReadIniStr(iniPath, L"TargetExe", "");
    if (!targetExeStr.empty()) {
        std::istringstream iss(targetExeStr);
        std::string item;
        while (std::getline(iss, item, ',')) {
            std::string t = Trim(Unquote(item));
            if (!t.empty()) cfg.targetExes.push_back(t);
        }
    }

    cfg.enableGui = GetPrivateProfileIntW(L"Loader", L"EnableGui", 1, iniPath.c_str()) != 0;
    std::string gb = ToLowerAscii(ReadIniStr(iniPath, L"GuiBackend", "auto"));
    if (gb == "dx11" || gb == "d3d11") cfg.guiBackend = gui::BackendPref::DX11;
    else if (gb == "dx9" || gb == "d3d9") cfg.guiBackend = gui::BackendPref::DX9;
    else if (gb == "opengl" || gb == "gl") cfg.guiBackend = gui::BackendPref::OpenGL;
    else if (gb == "popup") cfg.guiBackend = gui::BackendPref::Popup;
    else cfg.guiBackend = gui::BackendPref::Auto;
    cfg.toggleGuiKey = ParseKeyCombo(ReadIniStr(iniPath, L"ToggleGuiKey", "F10"), VK_F10);
    cfg.showGuiOnStartup = GetPrivateProfileIntW(L"Loader", L"ShowGuiOnStartup", 0, iniPath.c_str()) != 0;

    return cfg;
}

// ============================================================================
// .txt Mod File Parser (INI + Brace Blocks)
// ============================================================================
std::string StripConfigComment(const std::string& line) {
    bool inQ = false;
    char qch = 0;
    bool inBlockComment = false;
    int braceDepth = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (inBlockComment) {
            if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') {
                inBlockComment = false;
                ++i;
            }
            continue;
        }
        if (inQ) {
            if (c == '\\' && i + 1 < line.size()) ++i;
            else if (c == qch) inQ = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQ = true;
            qch = c;
        } else if (c == '{') {
            ++braceDepth;
        } else if (c == '}') {
            if (braceDepth > 0) --braceDepth;
        } else if (c == ';' && braceDepth == 0) {
            return line.substr(0, i);
        } else if (c == '#') {
            return (braceDepth == 0) ? line.substr(0, i) : line;
        } else if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
            return (braceDepth == 0) ? line.substr(0, i) : line;
        } else if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
            inBlockComment = true;
            ++i;
        }
    }
    return line;
}

// Scans a line inside a { ... } block, honoring string escapes (\" / \\),
// // and # line comments, and /* ... */ block comments.
// Returns the index of the '}' that drops depth to <= 0, or npos if still open.
size_t ScanBracesInLine(const std::string& s, size_t startIdx, int& depth, bool& inBlockComment) {
    bool inQ = false;
    char qch = 0;
    for (size_t i = startIdx; i < s.size(); ++i) {
        char c = s[i];
        if (inBlockComment) {
            if (c == '*' && i + 1 < s.size() && s[i + 1] == '/') {
                inBlockComment = false;
                ++i;
            }
            continue;
        }
        if (inQ) {
            if (c == '\\' && i + 1 < s.size()) ++i;
            else if (c == qch) inQ = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQ = true;
            qch = c;
        } else if (c == '#' || (c == '/' && i + 1 < s.size() && s[i + 1] == '/')) {
            break;
        } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
            inBlockComment = true;
            ++i;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth <= 0) {
                return i;
            }
        }
    }
    return std::string::npos;
}

bool ParseModTxtFile(const std::wstring& path, std::vector<ModSection>& outSections, std::string& outErr) {
    outSections.clear();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        outErr = "cannot open file";
        return false;
    }

    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (content.size() >= 3 &&
        static_cast<uint8_t>(content[0]) == 0xEF &&
        static_cast<uint8_t>(content[1]) == 0xBB &&
        static_cast<uint8_t>(content[2]) == 0xBF) {
        content.erase(0, 3); // strip UTF-8 BOM
    }

    std::vector<std::string> lines;
    {
        std::istringstream iss(content);
        std::string l;
        while (std::getline(iss, l)) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(std::move(l));
        }
    }

    ModSection implicitMod;
    implicitMod.type = "mod";
    bool hasCurrent = false;
    ModSection current;

    for (size_t idx = 0; idx < lines.size(); ++idx) {
        std::string stripped = Trim(StripConfigComment(lines[idx]));
        if (stripped.empty()) continue;

        if (stripped.front() == '[' && stripped.back() == ']') {
            if (hasCurrent) {
                outSections.push_back(std::move(current));
            }
            std::string secName = ToLowerAscii(Trim(stripped.substr(1, stripped.size() - 2)));
            current = ModSection{};
            current.type = secName;
            current.lineNum = idx + 1;
            hasCurrent = true;
            continue;
        }

        size_t eq = stripped.find('=');
        if (eq == std::string::npos) {
            char buf[256];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "line %zu: expected key = value", idx + 1);
            outErr = buf;
            return false;
        }

        std::string key = ToLowerAscii(Trim(stripped.substr(0, eq)));
        std::string val = Trim(stripped.substr(eq + 1));

        // Handle single-line or multi-line { ... } block
        if (!val.empty() && val.front() == '{') {
            int depth = 0;
            bool inBlockComment = false;
            size_t closePos = ScanBracesInLine(val, 0, depth, inBlockComment);
            if (closePos != std::string::npos) {
                val = val.substr(1, closePos - 1);
            } else {
                std::string body = val.substr(1);
                std::ostringstream oss;
                if (!Trim(body).empty()) oss << body << "\n";
                while (depth > 0 && idx + 1 < lines.size()) {
                    ++idx;
                    const std::string& rawLine = lines[idx];
                    size_t lineClose = ScanBracesInLine(rawLine, 0, depth, inBlockComment);
                    if (lineClose != std::string::npos) {
                        std::string tail = rawLine.substr(0, lineClose);
                        if (!Trim(tail).empty()) oss << tail << "\n";
                        break;
                    }
                    oss << rawLine << "\n";
                }
                if (depth > 0) {
                    char buf[128];
                    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "unterminated '{' block starting near line %zu", idx + 1);
                    outErr = buf;
                    return false;
                }
                val = oss.str();
            }
        }

        if (!hasCurrent) {
            current = ModSection{};
            current.type = "mod";
            current.lineNum = idx + 1;
            hasCurrent = true;
        }
        current.entries.push_back({key, val, idx + 1});
    }

    if (hasCurrent) {
        outSections.push_back(std::move(current));
    }
    return true;
}

const std::string* FindKey(const ModSection& sec, const char* key) {
    for (const auto& kv : sec.entries) {
        if (kv.key == key) return &kv.value;
    }
    return nullptr;
}

std::string GetKeyOr(const ModSection& sec, const char* key, const char* defVal = "") {
    const std::string* p = FindKey(sec, key);
    return p ? *p : std::string(defVal);
}

vm::CallAbi ParseAbiStr(const std::string& s) {
    std::string l = ToLowerAscii(Unquote(s));
    if (l == "cdecl") return vm::CallAbi::Cdecl;
    if (l == "stdcall") return vm::CallAbi::Stdcall;
    if (l == "thiscall") return vm::CallAbi::Thiscall;
    if (l == "fastcall") return vm::CallAbi::Fastcall;
    return vm::CallAbi::Auto;
}

bool EvalSectionCondition(
    const ModSection& sec,
    const mem::SymbolTable& syms,
    bool& outSkip,
    std::string& outErr) {
    outSkip = false;
    const std::string* condStr = FindKey(sec, "if");
    if (!condStr || condStr->empty()) return true;

    vm::CompiledExpr ce;
    if (!vm::CompileExpression(*condStr, ce, outErr)) {
        return false;
    }
    vm::ExecEnv env;
    env.vars = &g_vars;
    env.symbols = &syms;
    outSkip = !vm::EvalExpr(ce, env).AsBool();
    return true;
}

bool ParseVarValue(const std::string& raw, const mem::SymbolTable& syms, vm::Value& out, std::string& outErr) {
    vm::CompiledExpr ce;
    if (!vm::CompileExpression(raw, ce, outErr)) return false;
    vm::ExecEnv env;
    env.vars = &g_vars;
    env.symbols = &syms;
    out = vm::EvalExpr(ce, env);
    return true;
}

std::unordered_map<std::string, asmjit::VarValue> SnapshotAsmVars() {
    std::unordered_map<std::string, asmjit::VarValue> res;
    auto all = g_vars.SnapshotAll();
    for (const auto& [k, v] : all) {
        asmjit::VarValue av;
        if (v.kind == vm::Value::Kind::Float) {
            av.isFloat = true;
            av.fVal = v.f;
            float f32 = static_cast<float>(v.f);
            uint32_t bits = 0;
            std::memcpy(&bits, &f32, 4);
            av.iVal = bits;
        } else {
            av.isFloat = false;
            av.iVal = v.AsInt();
            av.fVal = v.AsFloat();
        }
        res[k] = av;
    }
    return res;
}

std::string ExpandPathMacros(const std::string& raw) {
    return fsutil::ExpandPathMacros(Unquote(raw));
}

bool VerifyExpectedBytesIfAny(
    const ModSection& sec,
    uintptr_t baseAddr,
    const char* label) {
    const std::string* expStr = FindKey(sec, "expected");
    if (!expStr || Trim(Unquote(*expStr)).empty()) return true;
    std::vector<mem::AobByte> pat;
    if (!mem::ParseAobPattern(*expStr, pat)) {
        logger::LogError("[%s] Invalid expected byte pattern: %s", label, expStr->c_str());
        return false;
    }
    if (!mem::MatchAobAt(baseAddr, pat)) {
        mem::LogByteMismatch(label, baseAddr, pat);
        return false;
    }
    return true;
}

bool ExeNameMatchesList(const std::string& exeBaseName, const std::vector<std::string>& allowed) {
    if (allowed.empty()) return true;
    for (const auto& item : allowed) {
        if (EqualsIgnoreCase(exeBaseName, BaseNameUtf8(item)) ||
            WildcardMatch(item.c_str(), exeBaseName.c_str(), true)) {
            return true;
        }
    }
    return false;
}

bool ExeMatchesList(const std::vector<std::string>& allowed) {
    if (allowed.empty()) return true;
    std::string cur = BaseNameUtf8(WideToUtf8(logger::GetExeName()));
    return ExeNameMatchesList(cur, allowed);
}

// Lightweight early TargetExe check run before logger init, log rotation, or VEH/UEF setup.
bool EarlyCheckTargetExeMatches(HMODULE selfModule) {
    wchar_t dllPath[MAX_PATH] = {};
    std::wstring dllDir;
    DWORD dlen = GetModuleFileNameW(selfModule, dllPath, MAX_PATH);
    if (dlen > 0 && dlen < MAX_PATH) {
        std::wstring p(dllPath, dlen);
        size_t slash = p.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dllDir = p.substr(0, slash + 1);
        }
    }
    if (dllDir.empty()) {
        wchar_t cur[MAX_PATH] = {};
        DWORD clen = GetCurrentDirectoryW(MAX_PATH, cur);
        if (clen > 0 && clen < MAX_PATH) {
            dllDir.assign(cur, clen);
            if (dllDir.back() != L'\\') dllDir.push_back(L'\\');
        }
    }

    std::wstring iniPath = dllDir + L"modloader.ini";
    if (GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return true;
    }

    wchar_t targetBuf[1024] = {};
    GetPrivateProfileStringW(L"Loader", L"TargetExe", L"", targetBuf, 1024, iniPath.c_str());
    std::string targetExeStr = Trim(WideToUtf8(targetBuf));
    if (targetExeStr.empty()) {
        return true;
    }

    std::vector<std::string> allowed;
    std::istringstream iss(targetExeStr);
    std::string item;
    while (std::getline(iss, item, ',')) {
        std::string t = Trim(Unquote(item));
        if (!t.empty()) allowed.push_back(t);
    }
    if (allowed.empty()) {
        return true;
    }

    wchar_t exePath[MAX_PATH] = {};
    DWORD elen = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (elen == 0 || elen >= MAX_PATH) {
        return true;
    }
    std::string exeBaseName = BaseNameUtf8(WideToUtf8(std::wstring(exePath, elen)));
    return ExeNameMatchesList(exeBaseName, allowed);
}

std::vector<std::string> ParseCsvModules(const std::string& raw) {
    std::vector<std::string> out;
    std::istringstream iss(raw);
    std::string item;
    while (std::getline(iss, item, ',')) {
        std::string t = Trim(Unquote(item));
        if (!t.empty()) out.push_back(t);
    }
    return out;
}

std::string JoinStrings(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ", ";
        out += items[i];
    }
    return out;
}

void AppendUniqueMod(std::vector<std::string>& dst, const std::string& m) {
    for (const auto& existing : dst) {
        if (EqualsIgnoreCase(existing, m)) return;
    }
    dst.push_back(m);
}

std::vector<std::string> CollectMissingModules(
    const std::string& addrExpr,
    const std::unordered_map<std::string, std::vector<std::string>>& deferredSymDeps) {
    std::vector<std::string> mods;
    std::vector<std::string> symRefs;
    mem::ExtractReferencedModules(addrExpr, mods, symRefs);

    std::vector<std::string> missing;
    for (const auto& m : mods) {
        if (!mem::IsModuleLoaded(m)) {
            AppendUniqueMod(missing, m);
        }
    }
    for (const auto& sym : symRefs) {
        auto it = deferredSymDeps.find(sym);
        if (it != deferredSymDeps.end()) {
            for (const auto& depMod : it->second) {
                if (!mem::IsModuleLoaded(depMod)) {
                    AppendUniqueMod(missing, depMod);
                }
            }
        }
    }
    return missing;
}

// ============================================================================
// Applying Individual Sections
// ============================================================================
bool ApplyDataSection(const ModSection& sec, mem::SymbolTable& syms, const std::string& fileLabel) {
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, syms, skip, err)) {
        logger::LogError("[%s] [Data] Bad condition: %s", fileLabel.c_str(), err.c_str());
        return false;
    }
    if (skip) return true;

    std::string name = Trim(Unquote(GetKeyOr(sec, "name")));
    if (!name.empty() && name[0] == '@') name = name.substr(1);
    if (name.empty()) {
        logger::LogError("[%s] [Data] Missing 'name'", fileLabel.c_str());
        return false;
    }

    size_t size = 64;
    if (const std::string* szStr = FindKey(sec, "size")) {
        vm::Value sv;
        if (!ParseVarValue(*szStr, syms, sv, err) || sv.AsInt() <= 0) {
            logger::LogError("[%s:%s] [Data] Invalid size: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
        size = static_cast<size_t>(std::min<int64_t>(sv.AsInt(), 16 * 1024 * 1024));
    }

    std::vector<uint8_t> initBytes;
    if (const std::string* initStr = FindKey(sec, "init")) {
        std::vector<mem::AobByte> pat;
        if (!mem::ParseAobPattern(*initStr, pat)) {
            logger::LogError("[%s:%s] [Data] Invalid init hex bytes: %s",
                             fileLabel.c_str(), name.c_str(), initStr->c_str());
            return false;
        }
        initBytes.reserve(pat.size());
        for (const auto& b : pat) {
            if (b.mask != 0xFF) {
                logger::LogError("[%s:%s] [Data] Wildcards not allowed in 'init'", fileLabel.c_str(), name.c_str());
                return false;
            }
            initBytes.push_back(b.value);
        }
    }

    std::string lowName = ToLowerAscii(name);
    uintptr_t blockAddr = 0;
    size_t blockSize = 0;
    bool reused = false;

    {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        auto it = g_namedDataBlocks.find(lowName);
        if (it != g_namedDataBlocks.end() && it->second.addr != 0 && it->second.size >= size) {
            blockAddr = it->second.addr;
            blockSize = it->second.size;
            reused = true;
        } else {
            uint8_t* memPtr = mem::AllocDataNear(mem::GetExeBase(), size);
            if (!memPtr) {
                logger::LogError("[%s:%s] [Data] AllocDataNear(%zu) failed",
                                 fileLabel.c_str(), name.c_str(), size);
                return false;
            }
            std::memset(memPtr, 0, size);
            blockAddr = reinterpret_cast<uintptr_t>(memPtr);
            blockSize = size;
            g_namedDataBlocks[lowName] = NamedDataBlock{blockAddr, blockSize};
        }
        if (!initBytes.empty()) {
            size_t copyLen = std::min(initBytes.size(), blockSize);
            std::memcpy(reinterpret_cast<void*>(blockAddr), initBytes.data(), copyLen);
        }
    }

    syms.symbols["data:" + lowName] = blockAddr;
    logger::LogInfo("[Data] '@data:%s' -> 0x%llX (%zuB, %s)",
                    name.c_str(),
                    static_cast<unsigned long long>(blockAddr),
                    blockSize,
                    reused ? "reused" : "new");
    return true;
}

bool ApplyPatchSection(
    const ModSection& sec,
    const std::shared_ptr<mem::SymbolTable>& syms,
    const std::string& fileLabel) {
    std::string name = Unquote(GetKeyOr(sec, "name", ("Patch@" + std::to_string(sec.lineNum)).c_str()));
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, *syms, skip, err)) {
        logger::LogError("[%s:%s] Bad condition: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (skip) {
        logger::LogDebug("[%s:%s] Skipped (if=false)", fileLabel.c_str(), name.c_str());
        return true;
    }

    std::string targetStr = GetKeyOr(sec, "target");
    if (targetStr.empty()) {
        logger::LogError("[%s:%s] Missing 'target'", fileLabel.c_str(), name.c_str());
        return false;
    }
    uintptr_t targetAddr = 0;
    if (!mem::ResolveAddressExpression(targetStr, *syms, targetAddr, err)) {
        logger::LogError("[%s:%s] Target resolve failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }

    if (!VerifyExpectedBytesIfAny(sec, targetAddr, name.c_str())) {
        return false;
    }

    int64_t off = 0;
    if (const std::string* offStr = FindKey(sec, "offset")) {
        vm::Value ov;
        if (!ParseVarValue(*offStr, *syms, ov, err)) {
            logger::LogError("[%s:%s] Invalid offset: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
        off = ov.AsInt();
    }
    uintptr_t writeAddr = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr) + static_cast<intptr_t>(off));

    std::vector<uint8_t> patchedBytes;
    std::string logDesc;

    if (const std::string* bytesStr = FindKey(sec, "bytes")) {
        std::vector<mem::AobByte> pat;
        if (!mem::ParseAobPattern(*bytesStr, pat)) {
            logger::LogError("[%s:%s] Invalid hex bytes: %s", fileLabel.c_str(), name.c_str(), bytesStr->c_str());
            return false;
        }
        patchedBytes.reserve(pat.size());
        for (const auto& b : pat) {
            if (b.mask != 0xFF) {
                logger::LogError("[%s:%s] Wildcards not allowed in 'bytes'", fileLabel.c_str(), name.c_str());
                return false;
            }
            patchedBytes.push_back(b.value);
        }
        logDesc = std::to_string(patchedBytes.size()) + " byte(s)";
    } else if (const std::string* nopStr = FindKey(sec, "nop")) {
        vm::Value nv;
        if (!ParseVarValue(*nopStr, *syms, nv, err) || nv.AsInt() <= 0) {
            logger::LogError("[%s:%s] Invalid nop count", fileLabel.c_str(), name.c_str());
            return false;
        }
        size_t n = static_cast<size_t>(nv.AsInt());
        patchedBytes.assign(n, 0x90);
        logDesc = std::to_string(n) + " NOP(s)";
    } else {
        bool foundTyped = false;
        bool typedErr = false;
        auto tryTyped = [&](const char* key, size_t sz, auto writer) {
            if (foundTyped) return;
            const std::string* vs = FindKey(sec, key);
            if (!vs) return;
            foundTyped = true;
            vm::Value v;
            if (!ParseVarValue(*vs, *syms, v, err)) {
                logger::LogError("[%s:%s] Invalid %s expression: %s", fileLabel.c_str(), name.c_str(), key, err.c_str());
                typedErr = true;
                return;
            }
            patchedBytes.resize(sz);
            writer(v, patchedBytes.data());
            logDesc = std::string(key) + "=" + v.AsString();
        };

        tryTyped("u8", 1, [](const vm::Value& v, uint8_t* b) { b[0] = static_cast<uint8_t>(v.AsUInt()); });
        tryTyped("i8", 1, [](const vm::Value& v, uint8_t* b) { int8_t x = static_cast<int8_t>(v.AsInt()); std::memcpy(b, &x, 1); });
        tryTyped("u16", 2, [](const vm::Value& v, uint8_t* b) { uint16_t x = static_cast<uint16_t>(v.AsUInt()); std::memcpy(b, &x, 2); });
        tryTyped("i16", 2, [](const vm::Value& v, uint8_t* b) { int16_t x = static_cast<int16_t>(v.AsInt()); std::memcpy(b, &x, 2); });
        tryTyped("u32", 4, [](const vm::Value& v, uint8_t* b) { uint32_t x = static_cast<uint32_t>(v.AsUInt()); std::memcpy(b, &x, 4); });
        tryTyped("i32", 4, [](const vm::Value& v, uint8_t* b) { int32_t x = static_cast<int32_t>(v.AsInt()); std::memcpy(b, &x, 4); });
        tryTyped("u64", 8, [](const vm::Value& v, uint8_t* b) { uint64_t x = v.AsUInt(); std::memcpy(b, &x, 8); });
        tryTyped("i64", 8, [](const vm::Value& v, uint8_t* b) { int64_t x = v.AsInt(); std::memcpy(b, &x, 8); });
        tryTyped("f32", 4, [](const vm::Value& v, uint8_t* b) { float x = static_cast<float>(v.AsFloat()); std::memcpy(b, &x, 4); });
        tryTyped("f64", 8, [](const vm::Value& v, uint8_t* b) { double x = v.AsFloat(); std::memcpy(b, &x, 8); });
        if (typedErr) return true;

        if (!foundTyped) {
            if (const std::string* asc = FindKey(sec, "ascii")) {
                std::string txt = Unquote(*asc);
                size_t pad = txt.size() + 1;
                if (const std::string* zp = FindKey(sec, "zero_pad")) {
                    pad = std::max<size_t>(pad, static_cast<size_t>(std::atoi(zp->c_str())));
                }
                patchedBytes.assign(pad, 0);
                std::memcpy(patchedBytes.data(), txt.data(), std::min(txt.size(), pad - 1));
                logDesc = "ascii " + std::to_string(patchedBytes.size()) + "B";
            } else if (const std::string* u16 = FindKey(sec, "utf16")) {
                std::wstring w = Utf8ToWide(Unquote(*u16));
                size_t byteNeed = (w.size() + 1) * 2;
                if (const std::string* zp = FindKey(sec, "zero_pad")) {
                    byteNeed = std::max<size_t>(byteNeed, static_cast<size_t>(std::atoi(zp->c_str())));
                }
                patchedBytes.assign(byteNeed, 0);
                size_t copyBytes = std::min(w.size() * 2, byteNeed >= 2 ? byteNeed - 2 : 0);
                std::memcpy(patchedBytes.data(), w.data(), copyBytes);
                logDesc = "utf16 " + std::to_string(patchedBytes.size()) + "B";
            } else {
                logger::LogError("[%s:%s] No write directive specified in [Patch]", fileLabel.c_str(), name.c_str());
                return false;
            }
        }
    }

    const std::string* enIf = FindKey(sec, "enabled_if");
    if (!enIf || Trim(Unquote(*enIf)).empty()) {
        if (!mem::ApplyPatchBytes(writeAddr, patchedBytes.data(), patchedBytes.size(), name)) {
            logger::LogError("[%s:%s] Failed writing %s at 0x%llX",
                             fileLabel.c_str(), name.c_str(), logDesc.c_str(), static_cast<unsigned long long>(writeAddr));
            return false;
        }
        logger::LogInfo("[Patch] '%s' (%s) at 0x%llX",
                        name.c_str(), logDesc.c_str(), static_cast<unsigned long long>(writeAddr));
        return true;
    }

    vm::CompiledExpr enExpr;
    if (!vm::CompileExpression(*enIf, enExpr, err)) {
        logger::LogError("[%s:%s] enabled_if compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    vm::BindExpression(enExpr, &g_vars, syms.get());

    std::vector<uint8_t> origBytes(patchedBytes.size());
    if (!mem::SafeRead(writeAddr, origBytes.data(), origBytes.size())) {
        logger::LogError("[%s:%s] Failed reading original bytes at 0x%llX",
                         fileLabel.c_str(), name.c_str(), static_cast<unsigned long long>(writeAddr));
        return false;
    }

    vm::ExecEnv env;
    env.vars = &g_vars;
    env.symbols = syms.get();
    bool initOn = vm::EvalExpr(enExpr, env).AsBool();

    if (initOn) {
        if (!mem::ApplyPatchBytes(writeAddr, patchedBytes.data(), patchedBytes.size(), name)) {
            logger::LogError("[%s:%s] Failed writing %s at 0x%llX",
                             fileLabel.c_str(), name.c_str(), logDesc.c_str(), static_cast<unsigned long long>(writeAddr));
            return false;
        }
    } else {
        if (!mem::RecordPatchOriginal(writeAddr, patchedBytes.size(), name)) {
            logger::LogError("[%s:%s] Failed recording original bytes at 0x%llX",
                             fileLabel.c_str(), name.c_str(), static_cast<unsigned long long>(writeAddr));
            return false;
        }
    }

    LivePatchToggle toggle;
    toggle.name = name;
    toggle.addr = writeAddr;
    toggle.origBytes = std::move(origBytes);
    toggle.patchedBytes = std::move(patchedBytes);
    toggle.enabledIf = std::move(enExpr);
    toggle.symbols = syms;
    toggle.currentlyApplied = initOn;
    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_livePatchToggles.push_back(std::move(toggle));
    }

    logger::LogInfo("[Patch] '%s' (%s, enabled_if, initial=%s) at 0x%llX",
                    name.c_str(), logDesc.c_str(),
                    initOn ? "ON" : "OFF",
                    static_cast<unsigned long long>(writeAddr));
    return true;
}

bool ApplyCodecaveSection(
    const ModSection& sec,
    const std::shared_ptr<mem::SymbolTable>& syms,
    const std::string& fileLabel) {
    std::string name = Unquote(GetKeyOr(sec, "name", ("Codecave@" + std::to_string(sec.lineNum)).c_str()));
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, *syms, skip, err)) {
        logger::LogError("[%s:%s] Bad condition: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (skip) return true;

    std::string targetStr = GetKeyOr(sec, "target");
    std::string asmSrc = GetKeyOr(sec, "asm");
    if (asmSrc.empty()) asmSrc = GetKeyOr(sec, "code");
    if (targetStr.empty() || asmSrc.empty()) {
        logger::LogError("[%s:%s] [Codecave] requires 'target' and 'asm'", fileLabel.c_str(), name.c_str());
        return false;
    }

    uintptr_t targetAddr = 0;
    if (!mem::ResolveAddressExpression(targetStr, *syms, targetAddr, err)) {
        logger::LogError("[%s:%s] Target resolve failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (const std::string* offStr = FindKey(sec, "offset")) {
        vm::Value ov;
        if (ParseVarValue(*offStr, *syms, ov, err)) {
            targetAddr = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr) + static_cast<intptr_t>(ov.AsInt()));
        }
    }
    if (!VerifyExpectedBytesIfAny(sec, targetAddr, name.c_str())) {
        return false;
    }

    size_t stolenLen = 0;
    std::string stolenStr = ToLowerAscii(Trim(GetKeyOr(sec, "stolen", "auto")));
    if (stolenStr.empty() || stolenStr == "auto") {
        if (!mem::ComputeStolenLength(targetAddr, 5, stolenLen)) {
            logger::LogError("[%s:%s] LDE failed computing stolen length at 0x%llX",
                             fileLabel.c_str(), name.c_str(), static_cast<unsigned long long>(targetAddr));
            return false;
        }
    } else {
        stolenLen = static_cast<size_t>(std::atoi(stolenStr.c_str()));
        if (stolenLen < 5) {
            logger::LogError("[%s:%s] stolen length must be >= 5", fileLabel.c_str(), name.c_str());
            return false;
        }
    }

    uint8_t* cave = mem::AllocCaveNear(targetAddr, 1024);
    if (!cave) {
        logger::LogError("[%s:%s] AllocCaveNear failed", fileLabel.c_str(), name.c_str());
        return false;
    }

    // Build optional trampoline if asm references `trampoline` / `orig`
    size_t trampLen = 0;
    uint8_t* trampArea = cave + 768;
    bool hasTramp = mem::BuildRelocatedTrampoline(targetAddr, stolenLen, trampArea, 256, trampLen);

    auto varsSnap = SnapshotAsmVars();
    asmjit::AssembleContext actx;
    actx.caveVa = reinterpret_cast<uintptr_t>(cave);
    actx.resumeVa = targetAddr + stolenLen;
    actx.trampolineVa = hasTramp ? reinterpret_cast<uintptr_t>(trampArea) : 0;
    actx.stolenSrcVa = targetAddr;
    actx.stolenLen = stolenLen;
    actx.symbols = syms.get();
    actx.vars = &varsSnap;
    actx.resolveVarAddr = [](const std::string& vname) -> uintptr_t {
        auto* slot = g_vars.GetOrCreateSlot(vname);
        return slot ? reinterpret_cast<uintptr_t>(&slot->primary) : 0;
    };
    actx.resolveSpecialSym = ResolveSpecialSymbol;
    actx.autoAppendJumpResume = true;

    std::vector<uint8_t> codeBytes;
    if (!asmjit::AssembleBlock(asmSrc, actx, codeBytes, err)) {
        logger::LogError("[%s:%s] Assembler error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (codeBytes.size() > 768) {
        logger::LogError("[%s:%s] Assembled codecave exceeds 768 bytes", fileLabel.c_str(), name.c_str());
        return false;
    }

    std::memcpy(cave, codeBytes.data(), codeBytes.size());
    FlushInstructionCache(GetCurrentProcess(), cave, codeBytes.size());

    uintptr_t caveVa = reinterpret_cast<uintptr_t>(cave);
    const std::string* enIf = FindKey(sec, "enabled_if");
    if (!enIf || Trim(Unquote(*enIf)).empty()) {
        if (!mem::PatchJumpToCave(targetAddr, stolenLen, caveVa, name)) {
            logger::LogError("[%s:%s] Failed patching JMP to codecave", fileLabel.c_str(), name.c_str());
            return false;
        }
        logger::LogInfo("[Codecave] '%s' at 0x%llX (stolen=%zu, cave=0x%llX, size=%zuB)",
                        name.c_str(),
                        static_cast<unsigned long long>(targetAddr),
                        stolenLen,
                        static_cast<unsigned long long>(caveVa),
                        codeBytes.size());
        return true;
    }

    vm::CompiledExpr enExpr;
    if (!vm::CompileExpression(*enIf, enExpr, err)) {
        logger::LogError("[%s:%s] enabled_if compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    vm::BindExpression(enExpr, &g_vars, syms.get());

    std::vector<uint8_t> origBytes(stolenLen);
    if (!mem::SafeRead(targetAddr, origBytes.data(), stolenLen)) {
        logger::LogError("[%s:%s] Failed reading original bytes at 0x%llX",
                         fileLabel.c_str(), name.c_str(), static_cast<unsigned long long>(targetAddr));
        return false;
    }

    std::vector<uint8_t> jumpBytes(stolenLen, 0x90);
    intptr_t rel = static_cast<intptr_t>(caveVa) - static_cast<intptr_t>(targetAddr + 5);
    if (rel >= INT32_MIN && rel <= INT32_MAX) {
        jumpBytes[0] = 0xE9;
        int32_t r32 = static_cast<int32_t>(rel);
        std::memcpy(jumpBytes.data() + 1, &r32, 4);
    } else {
#ifdef TML_X64
        if (stolenLen < 14) {
            logger::LogError("[%s:%s] Far codecave JMP requires stolen >= 14 bytes", fileLabel.c_str(), name.c_str());
            return false;
        }
        jumpBytes[0] = 0xFF;
        jumpBytes[1] = 0x25;
        uint32_t zero = 0;
        uint64_t dst = static_cast<uint64_t>(caveVa);
        std::memcpy(jumpBytes.data() + 2, &zero, 4);
        std::memcpy(jumpBytes.data() + 6, &dst, 8);
#else
        logger::LogError("[%s:%s] Codecave JMP out of range", fileLabel.c_str(), name.c_str());
        return false;
#endif
    }

    vm::ExecEnv env;
    env.vars = &g_vars;
    env.symbols = syms.get();
    bool initOn = vm::EvalExpr(enExpr, env).AsBool();

    if (initOn) {
        if (!mem::ApplyPatchBytes(targetAddr, jumpBytes.data(), jumpBytes.size(), name)) {
            logger::LogError("[%s:%s] Failed patching JMP to codecave", fileLabel.c_str(), name.c_str());
            return false;
        }
    } else {
        if (!mem::RecordPatchOriginal(targetAddr, stolenLen, name)) {
            logger::LogError("[%s:%s] Failed recording codecave original bytes", fileLabel.c_str(), name.c_str());
            return false;
        }
    }

    LivePatchToggle toggle;
    toggle.name = name;
    toggle.addr = targetAddr;
    toggle.origBytes = std::move(origBytes);
    toggle.patchedBytes = std::move(jumpBytes);
    toggle.enabledIf = std::move(enExpr);
    toggle.symbols = syms;
    toggle.currentlyApplied = initOn;
    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_livePatchToggles.push_back(std::move(toggle));
    }

    logger::LogInfo("[Codecave] '%s' at 0x%llX (stolen=%zu, cave=0x%llX, size=%zuB, enabled_if, initial=%s)",
                    name.c_str(),
                    static_cast<unsigned long long>(targetAddr),
                    stolenLen,
                    static_cast<unsigned long long>(caveVa),
                    codeBytes.size(),
                    initOn ? "ON" : "OFF");
    return true;
}

bool ApplyHookOrTraceSection(
    const ModSection& sec,
    const std::shared_ptr<mem::SymbolTable>& syms,
    const std::string& fileLabel,
    bool isTrace) {
    std::string name = Unquote(GetKeyOr(sec, "name", ((isTrace ? "Trace@" : "Hook@") + std::to_string(sec.lineNum)).c_str()));
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, *syms, skip, err)) {
        logger::LogError("[%s:%s] Bad condition: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (skip) return true;

    std::string targetStr = GetKeyOr(sec, "target");
    if (targetStr.empty()) {
        logger::LogError("[%s:%s] Missing 'target'", fileLabel.c_str(), name.c_str());
        return false;
    }
    uintptr_t targetAddr = 0;
    if (!mem::ResolveAddressExpression(targetStr, *syms, targetAddr, err)) {
        logger::LogError("[%s:%s] Target resolve failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (const std::string* offStr = FindKey(sec, "offset")) {
        vm::Value ov;
        if (ParseVarValue(*offStr, *syms, ov, err)) {
            targetAddr = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr) + static_cast<intptr_t>(ov.AsInt()));
        }
    }
    if (!VerifyExpectedBytesIfAny(sec, targetAddr, name.c_str())) {
        return false;
    }

    auto rt = std::make_shared<vm::HookRuntime>();
    rt->name = name;
    rt->hookAddr = targetAddr;
    rt->isCallSite = ParseBoolStr(GetKeyOr(sec, "call_site", "false"), false);
    rt->abi = ParseAbiStr(GetKeyOr(sec, "abi", "auto"));
    if (const std::string* sb = FindKey(sec, "stack_bytes")) {
        rt->stackBytes = static_cast<int32_t>(std::atoi(sb->c_str()));
    }
    rt->vars = &g_vars;
    rt->symbols = syms;

    if (const std::string* flt = FindKey(sec, "filter")) {
        if (!Trim(Unquote(*flt)).empty()) {
            if (!vm::CompileExpression(*flt, rt->filterExpr, err)) {
                logger::LogError("[%s:%s] Filter compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
                return false;
            }
            vm::BindExpression(rt->filterExpr, &g_vars, syms.get());
        }
    }

    bool hasEnabledIf = false;
    if (const std::string* enIf = FindKey(sec, "enabled_if")) {
        if (!Trim(Unquote(*enIf)).empty()) {
            if (!vm::CompileExpression(*enIf, rt->enabledIf, err)) {
                logger::LogError("[%s:%s] enabled_if compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
                return false;
            }
            vm::BindExpression(rt->enabledIf, &g_vars, syms.get());
            vm::ExecEnv env;
            env.vars = &g_vars;
            env.symbols = syms.get();
            bool initOn = vm::EvalExpr(rt->enabledIf, env).AsBool();
            rt->liveEnabled.store(initOn, std::memory_order_release);
            hasEnabledIf = true;
        }
    }

    if (isTrace) {
        rt->isTraceOnly = true;
        rt->traceMessageTemplate = Unquote(GetKeyOr(sec, "message", "hit at {hookSiteVa:#x} arg1={arg1:#x} arg2={arg2:#x}"));
        rt->traceCompiledMsg = vm::CompileTemplate(rt->traceMessageTemplate, &g_vars, syms.get());
        if (const std::string* mh = FindKey(sec, "max_hits")) {
            rt->traceMaxHits = static_cast<uint32_t>(std::strtoul(mh->c_str(), nullptr, 0));
        }
        if (const std::string* tm = FindKey(sec, "throttle_ms")) {
            rt->traceThrottleMs = static_cast<uint32_t>(std::strtoul(tm->c_str(), nullptr, 0));
        }
        if (const std::string* sf = FindKey(sec, "stack_frames")) {
            rt->traceStackFrames = static_cast<uint32_t>(std::strtoul(sf->c_str(), nullptr, 0));
        }
        if (const std::string* cond = FindKey(sec, "condition")) {
            if (!vm::CompileExpression(*cond, rt->traceCondition, err)) {
                logger::LogError("[%s:%s] Trace condition compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
                return false;
            }
            vm::BindExpression(rt->traceCondition, &g_vars, syms.get());
        }
    } else {
        std::string enterSrc = GetKeyOr(sec, "on_enter");
        if (enterSrc.empty()) enterSrc = GetKeyOr(sec, "code");
        std::string leaveSrc = GetKeyOr(sec, "on_leave");

        if (!enterSrc.empty() && !vm::CompileProgram(enterSrc, rt->onEnter, err)) {
            logger::LogError("[%s:%s] on_enter compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
        if (!leaveSrc.empty() && !vm::CompileProgram(leaveSrc, rt->onLeave, err)) {
            logger::LogError("[%s:%s] on_leave compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
        if (rt->isCallSite &&
            (vm::ProgramUsesSkipOriginal(rt->onEnter) || vm::ProgramUsesSkipOriginal(rt->onLeave))) {
            logger::LogError("[%s:%s] skip_original() cannot be used inside a [Hook] with call_site=true; use return_val(0) to skip the call",
                             fileLabel.c_str(), name.c_str());
            return false;
        }
        vm::BindHookPrograms(rt->onEnter, rt->onLeave, &g_vars, syms.get());
        rt->sharedLocalCount = std::max(rt->onEnter.localCount, rt->onLeave.localCount);
    }

    if (!vm::InstallHookRuntime(rt, err)) {
        logger::LogError("[%s:%s] InstallHook failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }

    if (hasEnabledIf) {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_liveToggleHooks.push_back(rt);
    }

    logger::LogInfo("[%s] '%s' installed at 0x%llX (call_site=%d, stolen=%zu, native_filter=%d)",
                    isTrace ? "Trace" : "Hook",
                    name.c_str(),
                    static_cast<unsigned long long>(targetAddr),
                    rt->isCallSite ? 1 : 0,
                    rt->stolenLen,
                    rt->hasNativeFilter ? 1 : 0);
    return true;
}

// ============================================================================
// Load / Reload Pipeline
// ============================================================================
std::vector<ModFileSnapshot> CollectModFileSnapshots(const LoaderConfig& cfg) {
    std::vector<ModFileSnapshot> snaps;
    auto addIfExists = [&](const std::wstring& p) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad) &&
            (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            snaps.push_back({p, fad.ftLastWriteTime, (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow});
        }
    };

    addIfExists(logger::GetDllDir() + L"modloader.ini");
    addIfExists(logger::GetDllDir() + L"mod.txt");

    std::wstring modsDir = ResolveRelPath(cfg.modsDir);
    std::error_code ec;
    if (fs::exists(modsDir, ec) && fs::is_directory(modsDir, ec)) {
        std::vector<std::wstring> txts;
        for (const auto& entry : fs::directory_iterator(modsDir, ec)) {
            if (entry.is_regular_file(ec)) {
                std::wstring ext = ToLowerWide(entry.path().extension().wstring());
                if (ext == L".txt") {
                    txts.push_back(entry.path().wstring());
                }
            }
        }
        std::sort(txts.begin(), txts.end());
        for (const auto& t : txts) {
            addIfExists(t);
        }
    }
    return snaps;
}

bool SnapshotsEqual(const std::vector<ModFileSnapshot>& a, const std::vector<ModFileSnapshot>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].path != b[i].path || a[i].size != b[i].size ||
            CompareFileTime(&a[i].writeTime, &b[i].writeTime) != 0) {
            return false;
        }
    }
    return true;
}

void WaitForAnchorIfNeeded(const ModSection& modSec, const mem::SymbolTable& syms, const std::string& fileLabel) {
    const std::string* anchorStr = FindKey(modSec, "wait_anchor");
    const std::string* bytesStr = FindKey(modSec, "wait_bytes");
    if (!anchorStr || !bytesStr || anchorStr->empty() || bytesStr->empty()) return;

    uintptr_t anchorAddr = 0;
    std::string err;
    if (!mem::ResolveAddressExpression(*anchorStr, syms, anchorAddr, err)) {
        logger::LogWarn("[%s] wait_anchor resolve failed: %s", fileLabel.c_str(), err.c_str());
        return;
    }
    std::vector<mem::AobByte> pat;
    if (!mem::ParseAobPattern(*bytesStr, pat)) {
        logger::LogWarn("[%s] invalid wait_bytes pattern", fileLabel.c_str());
        return;
    }

    uint32_t timeoutMs = 30000;
    if (const std::string* toStr = FindKey(modSec, "wait_timeout_ms")) {
        timeoutMs = static_cast<uint32_t>(std::strtoul(toStr->c_str(), nullptr, 0));
    }

    uint64_t start = GetTickCount64();
    while (!g_stopRequested.load(std::memory_order_acquire)) {
        if (mem::MatchAobAt(anchorAddr, pat)) {
            logger::LogInfo("[%s] Readiness anchor matched at 0x%llX",
                            fileLabel.c_str(), static_cast<unsigned long long>(anchorAddr));
            return;
        }
        if (GetTickCount64() - start >= timeoutMs) {
            logger::LogWarn("[%s] Timed out waiting %ums for readiness anchor at 0x%llX",
                            fileLabel.c_str(), timeoutMs, static_cast<unsigned long long>(anchorAddr));
            return;
        }
        Sleep(50);
    }
}

bool DirContainsAnyFile(const std::wstring& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return false;
    for (const auto& entry : fs::recursive_directory_iterator(
             dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) return true;
    }
    return false;
}

void ApplyModSections(
    const std::vector<ModSection>& sections,
    const std::shared_ptr<mem::SymbolTable>& syms,
    const std::string& fileLabel,
    const std::string& modName,
    std::vector<file_redirect::RedirectRule>* redirectRules,
    window_helper::WindowConfig* winCfg,
    std::unordered_set<std::string>* seenVars,
    bool allowDefer) {
    std::unordered_map<std::string, std::vector<std::string>> deferredSymDeps;

    for (const auto& sec : sections) {
        if (sec.type == "mod") continue;

        if (sec.type == "vars" || sec.type == "var") {
            for (const auto& kv : sec.entries) {
                std::string vname = kv.key;
                if (!vname.empty() && vname[0] == '$') vname = vname.substr(1);
                vm::Value val;
                std::string err;
                if (!ParseVarValue(kv.value, *syms, val, err)) {
                    logger::LogError("[%s] Var '$%s' error: %s", fileLabel.c_str(), vname.c_str(), err.c_str());
                } else {
                    vm::Value savedVal;
                    if (ui::TryLoadSavedVarOverride(fileLabel, vname, savedVal)) {
                        val = savedVal;
                    }
                    g_vars.Set(vname, val);
                    if (seenVars) seenVars->insert(ToLowerAscii(vname));
                    ui::RegisterVarOrigin(vname, fileLabel);
                }
            }
        } else if (sec.type == "symbol" || sec.type == "symbols") {
            for (const auto& kv : sec.entries) {
                std::string sname = kv.key;
                if (!sname.empty() && sname[0] == '@') sname = sname.substr(1);
                std::string lowSname = ToLowerAscii(sname);
                if (allowDefer) {
                    auto missing = CollectMissingModules(kv.value, deferredSymDeps);
                    if (!missing.empty()) {
                        deferredSymDeps[lowSname] = missing;
                        DeferredSection ds;
                        ds.fileLabel = fileLabel;
                        ds.syms = syms;
                        ds.requiredModules = missing;
                        ds.isSymbol = true;
                        ds.symName = lowSname;
                        ds.symExpr = kv.value;
                        {
                            std::lock_guard<std::mutex> lock(g_runtimeMutex);
                            g_deferredSections.push_back(std::move(ds));
                        }
                        logger::LogInfo("[Deferred] [%s] Symbol '@%s' waiting for module(s): %s",
                                        fileLabel.c_str(), sname.c_str(), JoinStrings(missing).c_str());
                        continue;
                    }
                }
                uintptr_t addr = 0;
                std::string err;
                if (!mem::ResolveAddressExpression(kv.value, *syms, addr, err)) {
                    logger::LogError("[%s] Symbol '@%s' failed: %s", fileLabel.c_str(), sname.c_str(), err.c_str());
                } else {
                    syms->symbols[lowSname] = addr;
                    logger::LogDebug("[%s] @%s = 0x%llX", fileLabel.c_str(), sname.c_str(), static_cast<unsigned long long>(addr));
                }
            }
        } else if (sec.type == "data") {
            ApplyDataSection(sec, *syms, fileLabel);
        } else if (sec.type == "patch" || sec.type == "codecave" || sec.type == "asm" ||
                   sec.type == "hook" || sec.type == "trace") {
            if (allowDefer) {
                std::string targetStr = GetKeyOr(sec, "target");
                if (!targetStr.empty()) {
                    auto missing = CollectMissingModules(targetStr, deferredSymDeps);
                    if (!missing.empty()) {
                        std::string label = Unquote(GetKeyOr(sec, "name", (sec.type + "@" + std::to_string(sec.lineNum)).c_str()));
                        DeferredSection ds;
                        ds.fileLabel = fileLabel;
                        ds.syms = syms;
                        ds.requiredModules = missing;
                        ds.isSymbol = false;
                        ds.sec = sec;
                        {
                            std::lock_guard<std::mutex> lock(g_runtimeMutex);
                            g_deferredSections.push_back(std::move(ds));
                        }
                        logger::LogInfo("[Deferred] [%s] [%s] '%s' waiting for module(s): %s",
                                        fileLabel.c_str(), sec.type.c_str(), label.c_str(), JoinStrings(missing).c_str());
                        continue;
                    }
                }
            }
            if (sec.type == "patch") {
                ApplyPatchSection(sec, syms, fileLabel);
            } else if (sec.type == "codecave" || sec.type == "asm") {
                ApplyCodecaveSection(sec, syms, fileLabel);
            } else if (sec.type == "hook") {
                ApplyHookOrTraceSection(sec, syms, fileLabel, false);
            } else {
                ApplyHookOrTraceSection(sec, syms, fileLabel, true);
            }
        } else if (sec.type == "tick" || sec.type == "freeze") {
            bool skip = false;
            std::string err;
            if (!EvalSectionCondition(sec, *syms, skip, err)) {
                logger::LogError("[%s] [Tick] condition error: %s", fileLabel.c_str(), err.c_str());
                continue;
            }
            if (skip) continue;
            TickEntry te;
            te.name = Unquote(GetKeyOr(sec, "name", ("Tick@" + std::to_string(sec.lineNum)).c_str()));
            if (const std::string* iv = FindKey(sec, "interval_ms")) {
                te.intervalMs = static_cast<uint32_t>(std::strtoul(iv->c_str(), nullptr, 0));
            }
            std::string codeSrc = GetKeyOr(sec, "code");
            if (!codeSrc.empty() && vm::CompileProgram(codeSrc, te.code, err)) {
                te.symbols = *syms;
                vm::BindProgram(te.code, &g_vars, &te.symbols);
                std::lock_guard<std::mutex> lock(g_runtimeMutex);
                g_ticks.push_back(std::move(te));
            } else {
                logger::LogError("[%s:%s] [Tick] compile error: %s", fileLabel.c_str(), te.name.c_str(), err.c_str());
            }
        } else if (sec.type == "hotkey") {
            bool skip = false;
            std::string err;
            if (!EvalSectionCondition(sec, *syms, skip, err)) {
                logger::LogError("[%s] [Hotkey] condition error: %s", fileLabel.c_str(), err.c_str());
                continue;
            }
            if (skip) continue;
            HotkeyEntry hk;
            hk.name = Unquote(GetKeyOr(sec, "name", ("Hotkey@" + std::to_string(sec.lineNum)).c_str()));
            hk.key = ParseKeyCombo(GetKeyOr(sec, "key"), 0);
            std::string tv = Unquote(GetKeyOr(sec, "toggle"));
            if (!tv.empty() && tv[0] == '$') tv = tv.substr(1);
            hk.toggleVar = ToLowerAscii(tv);
            hk.beep = ParseBoolStr(GetKeyOr(sec, "beep", "false"), false);
            std::string pressSrc = GetKeyOr(sec, "on_press");
            if (pressSrc.empty()) pressSrc = GetKeyOr(sec, "code");
            if (!pressSrc.empty() && !vm::CompileProgram(pressSrc, hk.onPress, err)) {
                logger::LogError("[%s:%s] [Hotkey] compile error: %s", fileLabel.c_str(), hk.name.c_str(), err.c_str());
                continue;
            }
            if (hk.key.vk != 0) {
                hk.symbols = *syms;
                vm::BindProgram(hk.onPress, &g_vars, &hk.symbols);
                std::lock_guard<std::mutex> lock(g_runtimeMutex);
                g_hotkeys.push_back(std::move(hk));
            } else {
                logger::LogWarn("[%s:%s] [Hotkey] missing/invalid key", fileLabel.c_str(), hk.name.c_str());
            }
        } else if (sec.type == "fileredirect") {
            if (!redirectRules) continue;
            bool skip = false;
            std::string err;
            if (!EvalSectionCondition(sec, *syms, skip, err) || skip) continue;
            file_redirect::RedirectRule rr;
            rr.name = Unquote(GetKeyOr(sec, "name", "Rule"));
            if (const std::string* ld = FindKey(sec, "loose_dir")) {
                rr.looseDir = Utf8ToWide(ExpandPathMacros(*ld));
            }
            if (const std::string* m = FindKey(sec, "match")) {
                rr.matchPattern = Utf8ToWide(ExpandPathMacros(*m));
            }
            if (const std::string* t = FindKey(sec, "to")) {
                rr.toPath = Utf8ToWide(ExpandPathMacros(*t));
            }
            if (const std::string* rd = FindKey(sec, "replace_dir")) {
                rr.replaceDir = Utf8ToWide(ExpandPathMacros(*rd));
            }
            redirectRules->push_back(std::move(rr));
        } else if (sec.type == "window") {
            if (!winCfg) continue;
            bool skip = false;
            std::string err;
            if (!EvalSectionCondition(sec, *syms, skip, err) || skip) continue;
            winCfg->active = true;
            if (const std::string* b = FindKey(sec, "borderless")) winCfg->borderless = ParseBoolStr(*b, false);
            if (const std::string* w = FindKey(sec, "width")) winCfg->width = std::atoi(w->c_str());
            if (const std::string* h = FindKey(sec, "height")) winCfg->height = std::atoi(h->c_str());
            if (const std::string* px = FindKey(sec, "pos_x")) {
                if (!EqualsIgnoreCase(Unquote(*px), "auto")) {
                    winCfg->hasPosX = true;
                    winCfg->posX = std::atoi(px->c_str());
                }
            }
            if (const std::string* py = FindKey(sec, "pos_y")) {
                if (!EqualsIgnoreCase(Unquote(*py), "auto")) {
                    winCfg->hasPosY = true;
                    winCfg->posY = std::atoi(py->c_str());
                }
            }
            if (const std::string* pt = FindKey(sec, "prevent_topmost")) {
                winCfg->preventTopmost = ParseBoolStr(*pt, true);
            }
        } else if (sec.type == "ui") {
            bool skip = false;
            std::string err;
            if (!EvalSectionCondition(sec, *syms, skip, err)) {
                logger::LogError("[%s] [UI] condition error: %s", fileLabel.c_str(), err.c_str());
                continue;
            }
            if (skip) continue;
            std::string tabTitle = Unquote(GetKeyOr(sec, "tab", modName.c_str()));
            std::string widgetsBlock = GetKeyOr(sec, "widgets");
            if (!widgetsBlock.empty()) {
                std::vector<ui::UiWidget> widgets;
                if (!ui::ParseUiWidgetsBlock(widgetsBlock, *syms, fileLabel, widgets, err)) {
                    logger::LogError("[%s] [UI] parse error: %s", fileLabel.c_str(), err.c_str());
                } else {
                    ui::AddUiTabSection(tabTitle, std::move(widgets));
                }
            }
        } else if (sec.type == "hud") {
            std::string hudName = Unquote(GetKeyOr(sec, "name", ("Hud@" + std::to_string(sec.lineNum)).c_str()));
            ui::HudSection hud;
            hud.name = hudName;
            hud.symbols = *syms;
            std::string err;
            if (const std::string* condStr = FindKey(sec, "if")) {
                if (!condStr->empty() && !vm::CompileExpression(*condStr, hud.visibleIf, err)) {
                    logger::LogError("[%s:%s] [HUD] 'if' compile error: %s", fileLabel.c_str(), hudName.c_str(), err.c_str());
                    continue;
                }
            }
            if (const std::string* cornerStr = FindKey(sec, "corner")) {
                if (!cornerStr->empty() && !vm::CompileExpression(*cornerStr, hud.cornerExpr, err)) {
                    logger::LogError("[%s:%s] [HUD] 'corner' compile error: %s", fileLabel.c_str(), hudName.c_str(), err.c_str());
                    continue;
                }
            }
            if (const std::string* aStr = FindKey(sec, "alpha")) {
                hud.alpha = std::clamp(std::strtof(aStr->c_str(), nullptr), 0.15f, 1.0f);
            }
            if (const std::string* wStr = FindKey(sec, "width")) {
                hud.width = std::clamp(std::strtof(wStr->c_str(), nullptr), 160.0f, 900.0f);
            }
            std::string widgetsBlock = GetKeyOr(sec, "widgets");
            if (!widgetsBlock.empty()) {
                if (!ui::ParseUiWidgetsBlock(widgetsBlock, *syms, fileLabel, hud.widgets, err)) {
                    logger::LogError("[%s:%s] [HUD] parse error: %s", fileLabel.c_str(), hudName.c_str(), err.c_str());
                } else {
                    ui::AddHudSection(std::move(hud));
                }
            }
        } else {
            logger::LogWarn("[%s] Unknown section '[%s]'", fileLabel.c_str(), sec.type.c_str());
        }
    }
}

void UpdateDeferredFlag() {
    std::lock_guard<std::mutex> lock(g_runtimeMutex);
    g_hasDeferredWork.store(!g_deferredMods.empty() || !g_deferredSections.empty(), std::memory_order_release);
}

void ProcessDeferredItems() {
    std::vector<DeferredMod> readyMods;
    std::vector<DeferredSection> readySections;

    auto allLoaded = [](const std::vector<std::string>& req) {
        for (const auto& m : req) {
            if (!mem::IsModuleLoaded(m)) return false;
        }
        return true;
    };

    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        for (auto it = g_deferredSections.begin(); it != g_deferredSections.end();) {
            if (allLoaded(it->requiredModules)) {
                readySections.push_back(std::move(*it));
                it = g_deferredSections.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_deferredMods.begin(); it != g_deferredMods.end();) {
            if (allLoaded(it->requiredModules)) {
                readyMods.push_back(std::move(*it));
                it = g_deferredMods.erase(it);
            } else {
                ++it;
            }
        }
        g_hasDeferredWork.store(!g_deferredMods.empty() || !g_deferredSections.empty(), std::memory_order_release);
    }

    if (readySections.empty() && readyMods.empty()) {
        return;
    }

    mem::BeginPatchBatch();

    // Resolve deferred symbols before dependent patches/codecaves/hooks.
    for (const auto& ds : readySections) {
        if (!ds.isSymbol) continue;
        uintptr_t addr = 0;
        std::string err;
        if (!mem::ResolveAddressExpression(ds.symExpr, *ds.syms, addr, err)) {
            logger::LogError("[Deferred] [%s] Symbol '@%s' failed: %s",
                             ds.fileLabel.c_str(), ds.symName.c_str(), err.c_str());
        } else {
            ds.syms->symbols[ds.symName] = addr;
            logger::LogInfo("[Deferred] [%s] Symbol '@%s' = 0x%llX",
                            ds.fileLabel.c_str(), ds.symName.c_str(), static_cast<unsigned long long>(addr));
        }
    }

    for (const auto& ds : readySections) {
        if (ds.isSymbol) continue;
        if (ds.sec.type == "patch") {
            ApplyPatchSection(ds.sec, ds.syms, ds.fileLabel);
        } else if (ds.sec.type == "codecave" || ds.sec.type == "asm") {
            ApplyCodecaveSection(ds.sec, ds.syms, ds.fileLabel);
        } else if (ds.sec.type == "hook") {
            ApplyHookOrTraceSection(ds.sec, ds.syms, ds.fileLabel, false);
        } else if (ds.sec.type == "trace") {
            ApplyHookOrTraceSection(ds.sec, ds.syms, ds.fileLabel, true);
        }
    }

    for (const auto& dm : readyMods) {
        logger::LogInfo("[Deferred] Applying mod '%s' (%s) after module(s) loaded: %s",
                        dm.modName.c_str(), dm.fileLabel.c_str(), JoinStrings(dm.requiredModules).c_str());
        for (const auto& sec : dm.sections) {
            if (sec.type == "mod") {
                WaitForAnchorIfNeeded(sec, *dm.syms, dm.fileLabel);
                break;
            }
        }
        ApplyModSections(dm.sections, dm.syms, dm.fileLabel, dm.modName, nullptr, nullptr, nullptr, true);
    }

    mem::CommitPatchBatch();
    UpdateDeferredFlag();
    logger::LogInfo("[Deferred] Applied %zu section(s) and %zu mod(s).",
                    readySections.size(), readyMods.size());
}

void ApplyAllMods(bool isReload) {
    mem::Init();
    mem::SetSpecialSymbolResolver(ResolveSpecialSymbol);

    if (isReload) {
        logger::LogInfo("Hot-reloading mods...");
        vm::DeactivateAllHooks();
        audio::StopAllForReload();
        mem::RevertAllPatches();
        vm::TryReclaimRetiredHooks(50);
    }

    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_ticks.clear();
        g_hotkeys.clear();
        g_livePatchToggles.clear();
        g_liveToggleHooks.clear();
        g_symbolTables.clear();
        g_deferredMods.clear();
        g_deferredSections.clear();
        g_hasDeferredWork.store(false, std::memory_order_release);
    }

    LoaderConfig cfg = LoadGlobalIni();
    g_loaderCfg = cfg;
    logger::SetLevel(cfg.logLevel);

    if (!cfg.enabled) {
        audio::StopAllForReload();
        logger::UninstallCrashHandler();
        g_vars.Clear();
        logger::LogInfo("ModLoader disabled in modloader.ini (Enabled=0).");
        file_redirect::Configure({}, false, "*");
        window_helper::Configure({});
        return;
    }

    if (!ExeMatchesList(cfg.targetExes)) {
        logger::UninstallCrashHandler();
        g_vars.Clear();
        logger::LogInfo("Skipping mod loading: current EXE '%s' does not match TargetExe filter.",
                        WideToUtf8(logger::GetExeName()).c_str());
        file_redirect::Configure({}, false, "*");
        window_helper::Configure({});
        return;
    }

    if (cfg.debugConsole && !logger::IsConsoleOpen()) {
        logger::OpenConsole();
    }
    if (cfg.installCrashLogger) {
        logger::InstallCrashHandler();
    }

    // Collect mod files
    std::vector<std::wstring> modFiles;
    std::wstring rootMod = logger::GetDllDir() + L"mod.txt";
    if (GetFileAttributesW(rootMod.c_str()) != INVALID_FILE_ATTRIBUTES) {
        modFiles.push_back(rootMod);
    }
    std::wstring modsDir = ResolveRelPath(cfg.modsDir);
    std::error_code ec;
    if (fs::exists(modsDir, ec) && fs::is_directory(modsDir, ec)) {
        std::vector<std::wstring> dirTxts;
        for (const auto& entry : fs::directory_iterator(modsDir, ec)) {
            if (entry.is_regular_file(ec) && ToLowerWide(entry.path().extension().wstring()) == L".txt") {
                dirTxts.push_back(entry.path().wstring());
            }
        }
        std::sort(dirTxts.begin(), dirTxts.end());
        modFiles.insert(modFiles.end(), dirTxts.begin(), dirTxts.end());
    }

    std::vector<file_redirect::RedirectRule> redirectRules;
    if (cfg.looseFileOverride) {
        std::wstring looseDir = ResolveRelPath(cfg.looseFilesDir);
        if (DirContainsAnyFile(looseDir)) {
            file_redirect::RedirectRule globalLoose;
            globalLoose.name = "GlobalLooseFiles";
            globalLoose.looseDir = looseDir;
            redirectRules.push_back(std::move(globalLoose));
        }
    }

    window_helper::WindowConfig winCfg{};
    size_t loadedMods = 0;
    std::vector<std::string> loadedModNames;
    std::unordered_set<std::string> seenVars;
    ui::ClearUiState();
    ui::SetVarStore(&g_vars);
    mem::BeginPatchBatch();

    for (const auto& filePath : modFiles) {
        std::string fileLabel = BaseNameUtf8(WideToUtf8(filePath));
        std::vector<ModSection> sections;
        std::string parseErr;
        if (!ParseModTxtFile(filePath, sections, parseErr)) {
            logger::LogError("[%s] Parse error: %s", fileLabel.c_str(), parseErr.c_str());
            continue;
        }
        if (sections.empty()) continue;

        auto syms = std::make_shared<mem::SymbolTable>();
        syms->exeBase = mem::GetExeBase();
        syms->canonicalImageBase = mem::GetDefaultCanonicalBase();
        g_symbolTables.push_back(syms);

        // Pre-pass: check [Mod] header
        bool modEnabled = true;
        bool modDeferred = false;
        std::string modName = fileLabel;
        std::vector<std::string> waitModulesMissing;
        for (const auto& sec : sections) {
            if (sec.type == "mod") {
                if (const std::string* n = FindKey(sec, "name")) modName = Unquote(*n);
                if (const std::string* en = FindKey(sec, "enabled")) modEnabled = ParseBoolStr(*en, true);
                if (const std::string* ib = FindKey(sec, "image_base")) {
                    syms->canonicalImageBase = static_cast<uintptr_t>(_strtoui64(Unquote(*ib).c_str(), nullptr, 0));
                }
                if (const std::string* exeFilter = FindKey(sec, "exe")) {
                    auto allowed = ParseCsvModules(*exeFilter);
                    if (!ExeMatchesList(allowed)) {
                        modEnabled = false;
                        logger::LogInfo("[%s] Skipped (exe filter mismatch)", fileLabel.c_str());
                    }
                }
                if (modEnabled) {
                    if (const std::string* wm = FindKey(sec, "wait_module")) {
                        auto mods = ParseCsvModules(*wm);
                        for (const auto& m : mods) {
                            if (!mem::IsModuleLoaded(m)) {
                                AppendUniqueMod(waitModulesMissing, m);
                            }
                        }
                        if (!waitModulesMissing.empty()) {
                            modDeferred = true;
                        }
                    }
                }
                if (modEnabled && !modDeferred) {
                    WaitForAnchorIfNeeded(sec, *syms, fileLabel);
                }
                break;
            }
        }

        if (!modEnabled) {
            logger::LogInfo("[Mod] '%s' (%s) is disabled.", modName.c_str(), fileLabel.c_str());
            continue;
        }

        if (modDeferred) {
            logger::LogInfo("[Deferred] Mod '%s' (%s) waiting for module(s): %s",
                            modName.c_str(), fileLabel.c_str(), JoinStrings(waitModulesMissing).c_str());
            DeferredMod dm;
            dm.filePath = filePath;
            dm.fileLabel = fileLabel;
            dm.modName = modName;
            dm.requiredModules = std::move(waitModulesMissing);
            dm.sections = std::move(sections);
            dm.syms = syms;
            {
                std::lock_guard<std::mutex> lock(g_runtimeMutex);
                g_deferredMods.push_back(std::move(dm));
            }
            continue;
        }

        logger::LogInfo("[Mod] Loading '%s' (%s)...", modName.c_str(), fileLabel.c_str());
        ++loadedMods;
        loadedModNames.push_back(modName + " (" + fileLabel + ")");

        ApplyModSections(sections, syms, fileLabel, modName, &redirectRules, &winCfg, &seenVars, true);
    }

    mem::CommitPatchBatch();
    UpdateDeferredFlag();

    {
        std::lock_guard<std::mutex> vlock(g_vars.mutex);
        for (auto it = g_vars.globals.begin(); it != g_vars.globals.end();) {
            if (seenVars.find(it->first) == seenVars.end()) {
                it = g_vars.globals.erase(it);
            } else {
                ++it;
            }
        }
    }

    ui::SetLoadedModsList(loadedModNames);
    file_redirect::Configure(redirectRules, cfg.traceFileOpens, cfg.traceFileFilter);
    window_helper::Configure(winCfg);

    gui::GuiConfig gcfg;
    gcfg.enabled = cfg.enableGui;
    gcfg.backend = cfg.guiBackend;
    gcfg.toggleVk = cfg.toggleGuiKey.vk;
    gcfg.showOnStartup = cfg.showGuiOnStartup;
    gcfg.requireWindowFocus = cfg.requireWindowFocus;
    if (isReload) {
        gui::Reconfigure(gcfg);
    } else {
        gui::Start(gcfg);
    }

    logger::LogInfo("%s complete: %zu mod(s), %zu patch(es) active.",
                    isReload ? "Hot-reload" : "Load",
                    loadedMods,
                    mem::GetActivePatchCount());
}

DWORD WINAPI ModWorkerProc(LPVOID param) {
    HMODULE self = static_cast<HMODULE>(param);
    if (!EarlyCheckTargetExeMatches(self)) {
        return 0;
    }
    g_loaderActivated.store(true, std::memory_order_release);
    logger::Init(self);
    RegisterDllNotification();

    ApplyAllMods(false);
    if (g_hasDeferredWork.load(std::memory_order_acquire)) {
        ProcessDeferredItems();
    }

    auto lastSnaps = CollectModFileSnapshots(g_loaderCfg);
    std::vector<ModFileSnapshot> pendingSnaps;
    bool pendingChange = false;
    uint64_t changeDetectedMs = 0;
    uint64_t lastWatchCheckMs = GetTickCount64();
    uint64_t lastWinCheckMs = 0;
    uint64_t lastUiFreezeMs = 0;
    uint64_t lastReclaimMs = 0;
    uint64_t lastDeferredFallbackMs = GetTickCount64();
    uint64_t lastDllSeq = g_dllLoadSeq.load(std::memory_order_acquire);
    uint64_t lastVarEpoch = g_vars.GetChangeEpoch();

    while (!g_stopRequested.load(std::memory_order_acquire)) {
        uint64_t now = GetTickCount64();

        // 0. Deferred module-targeted mods/sections (woken by LdrRegisterDllNotification or fallback timer)
        if (g_hasDeferredWork.load(std::memory_order_acquire)) {
            uint64_t curDllSeq = g_dllLoadSeq.load(std::memory_order_acquire);
            if (curDllSeq != lastDllSeq || (now - lastDeferredFallbackMs >= 250)) {
                lastDllSeq = curDllSeq;
                lastDeferredFallbackMs = now;
                ProcessDeferredItems();
            }
        }

        // 1. Built-in Hotkeys (F5 reload, F9 debug console)
        if (PollKeyEdge(g_loaderCfg.hotReloadKey, g_loaderCfg.requireWindowFocus)) {
            g_reloadRequested.store(true, std::memory_order_release);
        }
        if (PollKeyEdge(g_loaderCfg.toggleConsoleKey, g_loaderCfg.requireWindowFocus)) {
            logger::ToggleConsole();
        }

        // 2. AutoReloadOnSave watcher with 300ms quiet debounce
        if (g_loaderCfg.autoReloadOnSave && (now - lastWatchCheckMs >= 250)) {
            lastWatchCheckMs = now;
            auto curSnaps = CollectModFileSnapshots(g_loaderCfg);
            if (!SnapshotsEqual(curSnaps, lastSnaps)) {
                if (!pendingChange || !SnapshotsEqual(curSnaps, pendingSnaps)) {
                    pendingSnaps = std::move(curSnaps);
                    pendingChange = true;
                    changeDetectedMs = now;
                } else if (now - changeDetectedMs >= 300) {
                    pendingChange = false;
                    g_reloadRequested.store(true, std::memory_order_release);
                }
            } else {
                pendingChange = false;
            }
        }

        // 3. Execute pending hot-reload
        if (g_reloadRequested.exchange(false, std::memory_order_acq_rel)) {
            ApplyAllMods(true);
            if (g_hasDeferredWork.load(std::memory_order_acquire)) {
                ProcessDeferredItems();
            }
            lastSnaps = CollectModFileSnapshots(g_loaderCfg);
            pendingChange = false;
            lastDllSeq = g_dllLoadSeq.load(std::memory_order_acquire);
            lastVarEpoch = g_vars.GetChangeEpoch();
        }

        // 4. User-defined [Hotkey]s & [Tick]s
        bool varTouchedByWorker = false;
        {
            std::lock_guard<std::mutex> lock(g_runtimeMutex);
            for (auto& hk : g_hotkeys) {
                if (PollKeyEdge(hk.key, g_loaderCfg.requireWindowFocus)) {
                    if (!hk.toggleVar.empty()) {
                        vm::Value cur;
                        g_vars.Get(hk.toggleVar, cur);
                        int64_t next = cur.AsBool() ? 0 : 1;
                        g_vars.Set(hk.toggleVar, vm::Value::MakeInt(next));
                        varTouchedByWorker = true;
                        logger::LogInfo("[Hotkey] '%s' -> $%s = %lld",
                                        hk.name.c_str(), hk.toggleVar.c_str(), static_cast<long long>(next));
                    }
                    if (!hk.onPress.empty()) {
                        vm::ExecEnv env;
                        env.vars = &g_vars;
                        env.symbols = &hk.symbols;
                        vm::ExecProgram(hk.onPress, env);
                        varTouchedByWorker = true;
                    }
                    if (hk.beep) {
                        Beep(880, 70);
                    }
                }
            }
            for (auto& t : g_ticks) {
                if (now - t.lastRunMs >= t.intervalMs) {
                    t.lastRunMs = now;
                    vm::ExecEnv env;
                    env.vars = &g_vars;
                    env.symbols = &t.symbols;
                    vm::ExecProgram(t.code, env);
                }
            }
        }

        uint64_t curVarEpoch = g_vars.GetChangeEpoch();
        if (varTouchedByWorker || curVarEpoch != lastVarEpoch) {
            lastVarEpoch = curVarEpoch;
            EvaluateLiveToggles();
        }

        // 5. UI memory freezes & window helper tick
        if (now - lastUiFreezeMs >= 50) {
            lastUiFreezeMs = now;
            ui::TickUiFreezes();
        }
        if (now - lastWinCheckMs >= 500) {
            lastWinCheckMs = now;
            window_helper::Tick();
        }
        if (now - lastReclaimMs >= 250) {
            lastReclaimMs = now;
            vm::TryReclaimRetiredHooks(0);
        }

        if (g_reloadEvent) {
            WaitForSingleObject(g_reloadEvent, 25);
        } else {
            Sleep(25);
        }
    }

    UnregisterDllNotification();
    return 0;
}

} // namespace

void StartWorker(HMODULE selfModule) {
    g_selfModule = selfModule;
    g_stopRequested.store(false, std::memory_order_release);
    if (!g_reloadEvent) {
        g_reloadEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    g_wakeEvent.store(g_reloadEvent, std::memory_order_release);
    g_workerThread = CreateThread(nullptr, 0, ModWorkerProc, selfModule, 0, nullptr);
}

void ShutdownWorker() {
    g_stopRequested.store(true, std::memory_order_release);
    if (g_reloadEvent) {
        SetEvent(g_reloadEvent);
    }
    if (g_workerThread) {
        WaitForSingleObject(g_workerThread, 1500);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
    UnregisterDllNotification();
    g_wakeEvent.store(nullptr, std::memory_order_release);
    if (g_reloadEvent) {
        CloseHandle(g_reloadEvent);
        g_reloadEvent = nullptr;
    }
    if (!g_loaderActivated.load(std::memory_order_acquire)) {
        return;
    }
    audio::BeginShutdownFromDllMain();
    gui::Shutdown();
    file_redirect::Shutdown();
    vm::DeactivateAllHooks();
    mem::RevertAllPatches();
    vm::ShutdownHookSystem();
    logger::Shutdown();
}

void RequestReload() {
    g_reloadRequested.store(true, std::memory_order_release);
    if (g_reloadEvent) {
        SetEvent(g_reloadEvent);
    }
}

void NotifyVarsChanged() {
    if (g_reloadEvent) {
        SetEvent(g_reloadEvent);
    }
}

} // namespace tml::mod_manager
