#include "ui_model.h"
#include "fs_utils.h"
#include "logger.h"
#include "mod_manager.h"
#include "ui_engine.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <sstream>

namespace tml::gui {
bool ToggleMenu();
}

namespace tml::ui {

namespace {

namespace fs = std::filesystem;

std::recursive_mutex g_uiMutex;
vm::VarStore* g_vars = nullptr;
std::vector<UiTab> g_tabs;
std::vector<HudSection> g_huds;
std::atomic<bool> g_hasAnyHudRegistered{false};
std::atomic<uint64_t> g_menuOpenGen{1};
std::vector<std::string> g_loadedMods;
std::unordered_map<std::string, std::string> g_varOrigins; // lowercase var -> modFileLabel
GuiAppearance g_appearance{};
bool g_appearanceLoaded = false;

char g_logFilter[64] = "";
bool g_logAutoScroll = true;

std::wstring GetSettingsIniPath() {
    std::wstring modsDir = logger::GetDllDir() + L"mods";
    std::error_code ec;
    fs::create_directories(modsDir, ec);
    return modsDir + L"\\mod_settings.ini";
}

std::string SanitizeIniSection(const std::string& modFileLabel) {
    std::string s = modFileLabel.empty() ? "default" : modFileLabel;
    for (char& c : s) {
        if (c == '[' || c == ']' || c == '=') c = '_';
    }
    return "Vars:" + s;
}

bool ParseUiMemType(const std::string& s, UiMemType& out) {
    std::string l = ToLowerAscii(Trim(s));
    if (l == "u8") { out = UiMemType::U8; return true; }
    if (l == "i8") { out = UiMemType::I8; return true; }
    if (l == "u16") { out = UiMemType::U16; return true; }
    if (l == "i16") { out = UiMemType::I16; return true; }
    if (l == "u32") { out = UiMemType::U32; return true; }
    if (l == "i32") { out = UiMemType::I32; return true; }
    if (l == "u64") { out = UiMemType::U64; return true; }
    if (l == "i64") { out = UiMemType::I64; return true; }
    if (l == "f32") { out = UiMemType::F32; return true; }
    if (l == "f64") { out = UiMemType::F64; return true; }
    if (l == "ascii" || l == "str") { out = UiMemType::Ascii; return true; }
    if (l == "utf16" || l == "wstr") { out = UiMemType::Utf16; return true; }
    return false;
}

bool ReadUiMemory(const UiBinding& b, vm::Value& outVal) {
    if (b.kind != UiBinding::Kind::Memory || b.addrExpr.empty()) return false;
    vm::ExecEnv env;
    env.vars = g_vars;
    env.symbols = &b.symbols;
    uintptr_t addr = static_cast<uintptr_t>(vm::EvalExpr(b.addrExpr, env).AsUInt());
    if (addr == 0) return false;

    switch (b.memType) {
        case UiMemType::U8: { uint8_t v = 0; if (!mem::SafeRead(addr, &v, 1)) return false; outVal = vm::Value::MakeInt(v); return true; }
        case UiMemType::I8: { int8_t v = 0; if (!mem::SafeRead(addr, &v, 1)) return false; outVal = vm::Value::MakeInt(v); return true; }
        case UiMemType::U16: { uint16_t v = 0; if (!mem::SafeRead(addr, &v, 2)) return false; outVal = vm::Value::MakeInt(v); return true; }
        case UiMemType::I16: { int16_t v = 0; if (!mem::SafeRead(addr, &v, 2)) return false; outVal = vm::Value::MakeInt(v); return true; }
        case UiMemType::U32: { uint32_t v = 0; if (!mem::SafeRead(addr, &v, 4)) return false; outVal = vm::Value::MakeUInt(v); return true; }
        case UiMemType::I32: { int32_t v = 0; if (!mem::SafeRead(addr, &v, 4)) return false; outVal = vm::Value::MakeInt(v); return true; }
        case UiMemType::U64: { uint64_t v = 0; if (!mem::SafeRead(addr, &v, 8)) return false; outVal = vm::Value::MakeUInt(v); return true; }
        case UiMemType::I64: { int64_t v = 0; if (!mem::SafeRead(addr, &v, 8)) return false; outVal = vm::Value::MakeInt(v); return true; }
        case UiMemType::F32: { float v = 0.0f; if (!mem::SafeRead(addr, &v, 4)) return false; outVal = vm::Value::MakeFloat(v); return true; }
        case UiMemType::F64: { double v = 0.0; if (!mem::SafeRead(addr, &v, 8)) return false; outVal = vm::Value::MakeFloat(v); return true; }
        case UiMemType::Ascii: {
            std::string s;
            for (size_t k = 0; k < b.maxStrLen; ++k) {
                char c = 0;
                if (!mem::SafeRead(addr + k, &c, 1) || c == '\0') break;
                s.push_back(c);
            }
            outVal = vm::Value::MakeStr(s);
            return true;
        }
        case UiMemType::Utf16: {
            std::wstring w;
            for (size_t k = 0; k < b.maxStrLen; ++k) {
                wchar_t c = 0;
                if (!mem::SafeRead(addr + k * 2, &c, 2) || c == L'\0') break;
                w.push_back(c);
            }
            outVal = vm::Value::MakeStr(WideToUtf8(w));
            return true;
        }
    }
    return false;
}

bool WriteUiMemory(const UiBinding& b, const vm::Value& val) {
    if (b.kind != UiBinding::Kind::Memory || b.addrExpr.empty()) return false;
    vm::ExecEnv env;
    env.vars = g_vars;
    env.symbols = &b.symbols;
    uintptr_t addr = static_cast<uintptr_t>(vm::EvalExpr(b.addrExpr, env).AsUInt());
    if (addr == 0 || !mem::IsReadable(addr, 1)) return false;

    switch (b.memType) {
        case UiMemType::U8: { uint8_t v = static_cast<uint8_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, 1); }
        case UiMemType::I8: { int8_t v = static_cast<int8_t>(val.AsInt()); return mem::SafeWrite(addr, &v, 1); }
        case UiMemType::U16: { uint16_t v = static_cast<uint16_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, 2); }
        case UiMemType::I16: { int16_t v = static_cast<int16_t>(val.AsInt()); return mem::SafeWrite(addr, &v, 2); }
        case UiMemType::U32: { uint32_t v = static_cast<uint32_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, 4); }
        case UiMemType::I32: { int32_t v = static_cast<int32_t>(val.AsInt()); return mem::SafeWrite(addr, &v, 4); }
        case UiMemType::U64: { uint64_t v = val.AsUInt(); return mem::SafeWrite(addr, &v, 8); }
        case UiMemType::I64: { int64_t v = val.AsInt(); return mem::SafeWrite(addr, &v, 8); }
        case UiMemType::F32: { float v = static_cast<float>(val.AsFloat()); return mem::SafeWrite(addr, &v, 4); }
        case UiMemType::F64: { double v = val.AsFloat(); return mem::SafeWrite(addr, &v, 8); }
        case UiMemType::Ascii: {
            if (!mem::IsReadable(addr, b.maxStrLen)) return false;
            std::vector<uint8_t> buf(b.maxStrLen, 0);
            std::string s = val.AsString();
            size_t copyLen = std::min(s.size(), b.maxStrLen > 0 ? b.maxStrLen - 1 : 0);
            std::memcpy(buf.data(), s.data(), copyLen);
            return mem::SafeWrite(addr, buf.data(), buf.size());
        }
        case UiMemType::Utf16: {
            size_t bytes = b.maxStrLen * 2;
            if (!mem::IsReadable(addr, bytes)) return false;
            std::vector<uint8_t> buf(bytes, 0);
            std::wstring w = Utf8ToWide(val.AsString());
            size_t copyBytes = std::min(w.size() * 2, bytes >= 2 ? bytes - 2 : 0);
            std::memcpy(buf.data(), w.data(), copyBytes);
            return mem::SafeWrite(addr, buf.data(), buf.size());
        }
    }
    return false;
}

// Split comma-separated args respecting (), [], {}, and quotes
std::vector<std::string> SplitWidgetArgs(const std::string& inner) {
    std::vector<std::string> args;
    std::string cur;
    int pDepth = 0, bDepth = 0, cDepth = 0;
    bool inQ = false;
    char qch = 0;

    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (inQ) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < inner.size()) cur.push_back(inner[++i]);
            else if (c == qch) inQ = false;
            continue;
        }
        if (c == '"' || c == '\'') { inQ = true; qch = c; cur.push_back(c); continue; }
        if (c == '#' || (c == '/' && i + 1 < inner.size() && inner[i + 1] == '/')) {
            while (i < inner.size() && inner[i] != '\n') cur.push_back(inner[i++]);
            if (i < inner.size()) cur.push_back('\n');
            continue;
        }
        if (c == '(') ++pDepth;
        else if (c == ')' && pDepth > 0) --pDepth;
        else if (c == '[') ++bDepth;
        else if (c == ']' && bDepth > 0) --bDepth;
        else if (c == '{') ++cDepth;
        else if (c == '}' && cDepth > 0) --cDepth;
        else if (c == ',' && pDepth == 0 && bDepth == 0 && cDepth == 0) {
            args.push_back(Trim(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!Trim(cur).empty()) args.push_back(Trim(cur));
    return args;
}

// Extract top-level widget calls like `checkbox(...)` across multi-line block
std::vector<std::string> ExtractWidgetCalls(const std::string& src) {
    std::vector<std::string> calls;
    size_t i = 0;
    while (i < src.size()) {
        // Skip whitespace and comments
        while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n' || src[i] == ';')) {
            ++i;
        }
        if (i >= src.size()) break;
        if (src[i] == '#' || (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/')) {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }

        size_t start = i;
        int pDepth = 0, bDepth = 0, cDepth = 0;
        bool inQ = false;
        char qch = 0;
        bool sawParen = false;
        while (i < src.size()) {
            char c = src[i];
            if (inQ) {
                if (c == '\\' && i + 1 < src.size()) ++i;
                else if (c == qch) inQ = false;
                ++i;
                continue;
            }
            if (c == '"' || c == '\'') { inQ = true; qch = c; ++i; continue; }
            if (c == '#' || (c == '/' && i + 1 < src.size() && src[i + 1] == '/')) {
                while (i < src.size() && src[i] != '\n') ++i;
                continue;
            }
            if (c == '(') { ++pDepth; sawParen = true; ++i; continue; }
            if (c == ')') {
                if (pDepth > 0) --pDepth;
                ++i;
                if (sawParen && pDepth == 0 && bDepth == 0 && cDepth == 0) break;
                continue;
            }
            if (c == '[') ++bDepth;
            else if (c == ']' && bDepth > 0) --bDepth;
            else if (c == '{') ++cDepth;
            else if (c == '}' && cDepth > 0) --cDepth;
            else if ((c == '\n' || c == ';') && !sawParen && pDepth == 0 && bDepth == 0 && cDepth == 0) break;
            ++i;
        }
        std::string call = Trim(src.substr(start, i - start));
        if (!call.empty()) calls.push_back(std::move(call));
    }
    return calls;
}

bool ParseMemoryBinding(const std::string& expr, const mem::SymbolTable& syms, UiBinding& out, std::string& outErr) {
    std::string s = Trim(expr);
    size_t lb = s.find('[');
    if (lb == std::string::npos || s.back() != ']') {
        outErr = "mem= expects type[addr_expr], e.g. u32[exe+0x1234]";
        return false;
    }
    std::string typeStr = s.substr(0, lb);
    std::string addrStr = Trim(s.substr(lb + 1, s.size() - lb - 2));
    if (!ParseUiMemType(typeStr, out.memType)) {
        outErr = "unknown memory type '" + typeStr + "'";
        return false;
    }
    if (!vm::CompileExpression(addrStr, out.addrExpr, outErr)) {
        return false;
    }
    out.kind = UiBinding::Kind::Memory;
    out.symbols = syms;
    return true;
}

bool ParseNamedDouble(const std::string& s, double& out) {
    std::string t = Trim(Unquote(s));
    if (t.empty()) return false;
    char* end = nullptr;
    double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str()) return false;
    out = v;
    return true;
}

} // namespace

void SetVarStore(vm::VarStore* vars) {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    g_vars = vars;
}

void LoadGuiAppearance() {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    std::wstring ini = GetSettingsIniPath();
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"Gui", L"UiScale", L"1.0", buf, 64, ini.c_str());
    float sc = static_cast<float>(_wtof(buf));
    if (sc >= 0.75f && sc <= 2.5f) g_appearance.uiScale = sc;

    GetPrivateProfileStringW(L"Gui", L"UiAlpha", L"0.94", buf, 64, ini.c_str());
    float al = static_cast<float>(_wtof(buf));
    if (al >= 0.35f && al <= 1.0f) g_appearance.uiAlpha = al;

    g_appearance.popupTopmost = GetPrivateProfileIntW(L"Gui", L"PopupTopmost", 0, ini.c_str()) != 0;
    g_appearanceLoaded = true;
}

void SaveGuiAppearance() {
    GuiAppearance app;
    {
        std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
        app = g_appearance;
    }
    std::wstring ini = GetSettingsIniPath();
    wchar_t buf[64];
    _snwprintf_s(buf, _TRUNCATE, L"%.2f", app.uiScale);
    WritePrivateProfileStringW(L"Gui", L"UiScale", buf, ini.c_str());
    _snwprintf_s(buf, _TRUNCATE, L"%.2f", app.uiAlpha);
    WritePrivateProfileStringW(L"Gui", L"UiAlpha", buf, ini.c_str());
    WritePrivateProfileStringW(L"Gui", L"PopupTopmost", app.popupTopmost ? L"1" : L"0", ini.c_str());
}

GuiAppearance GetGuiAppearance() {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    return g_appearance;
}

void SetGuiAppearance(const GuiAppearance& app) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
        g_appearance = app;
    }
    SaveGuiAppearance();
}

bool TryLoadSavedVarOverride(const std::string& modFileLabel, const std::string& varName, vm::Value& outVal) {
    std::wstring ini = GetSettingsIniPath();
    std::wstring sec = Utf8ToWide(SanitizeIniSection(modFileLabel));
    std::wstring key = Utf8ToWide(ToLowerAscii(varName));
    wchar_t buf[512] = {};
    DWORD n = GetPrivateProfileStringW(sec.c_str(), key.c_str(), L"__TML_NONE__", buf, 512, ini.c_str());
    if (n == 0 || wcscmp(buf, L"__TML_NONE__") == 0) return false;

    std::string raw = WideToUtf8(buf);
    if (raw.rfind("f:", 0) == 0) {
        outVal = vm::Value::MakeFloat(std::strtod(raw.c_str() + 2, nullptr));
        return true;
    }
    if (raw.rfind("i:", 0) == 0) {
        outVal = vm::Value::MakeInt(_strtoi64(raw.c_str() + 2, nullptr, 0));
        return true;
    }
    if (raw.rfind("s:", 0) == 0) {
        outVal = vm::Value::MakeStr(raw.substr(2));
        return true;
    }
    return false;
}

void SaveUserVarOverride(const std::string& modFileLabel, const std::string& varName, const vm::Value& val) {
    std::wstring ini = GetSettingsIniPath();
    std::wstring sec = Utf8ToWide(SanitizeIniSection(modFileLabel));
    std::wstring key = Utf8ToWide(ToLowerAscii(varName));
    std::string encoded;
    if (val.kind == vm::Value::Kind::Float) {
        char b[64];
        _snprintf_s(b, sizeof(b), _TRUNCATE, "f:%.6f", val.f);
        encoded = b;
    } else if (val.kind == vm::Value::Kind::Str) {
        encoded = "s:" + val.s;
    } else {
        char b[64];
        _snprintf_s(b, sizeof(b), _TRUNCATE, "i:%lld", static_cast<long long>(val.i));
        encoded = b;
    }
    WritePrivateProfileStringW(sec.c_str(), key.c_str(), Utf8ToWide(encoded).c_str(), ini.c_str());
}

void ResetAllSavedVarOverrides() {
    std::wstring ini = GetSettingsIniPath();
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini.c_str());
    SaveGuiAppearance();
    logger::LogInfo("[UI] Reset saved UI variable overrides in mods\\mod_settings.ini");
    mod_manager::RequestReload();
}

void ClearUiState() {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    g_tabs.clear();
    g_huds.clear();
    g_hasAnyHudRegistered.store(false, std::memory_order_release);
    g_loadedMods.clear();
    g_varOrigins.clear();
}

void AddHudSection(HudSection sec) {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    g_huds.push_back(std::move(sec));
    g_hasAnyHudRegistered.store(true, std::memory_order_release);
}

void SetLoadedModsList(const std::vector<std::string>& mods) {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    g_loadedMods = mods;
}

void RegisterVarOrigin(const std::string& varName, const std::string& modFileLabel) {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    g_varOrigins[ToLowerAscii(varName)] = modFileLabel;
}

void AddUiTabSection(const std::string& tabTitle, std::vector<UiWidget> widgets) {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    std::string title = tabTitle.empty() ? "Mod Controls" : tabTitle;
    for (auto& tab : g_tabs) {
        if (EqualsIgnoreCase(tab.title, title)) {
            for (auto& w : widgets) tab.widgets.push_back(std::move(w));
            return;
        }
    }
    UiTab t;
    t.title = title;
    t.widgets = std::move(widgets);
    g_tabs.push_back(std::move(t));
}

bool ParseUiWidgetsBlock(
    const std::string& blockText,
    const mem::SymbolTable& syms,
    const std::string& modFileLabel,
    std::vector<UiWidget>& outWidgets,
    std::string& outError) {
    outWidgets.clear();
    auto calls = ExtractWidgetCalls(blockText);

    for (const auto& callStr : calls) {
        size_t lp = callStr.find('(');
        std::string fn;
        std::string inner;
        if (lp == std::string::npos) {
            fn = ToLowerAscii(Trim(callStr));
        } else {
            if (callStr.back() != ')') {
                outError = "missing ')' in widget: " + callStr;
                return false;
            }
            fn = ToLowerAscii(Trim(callStr.substr(0, lp)));
            inner = callStr.substr(lp + 1, callStr.size() - lp - 2);
        }

        auto args = inner.empty() ? std::vector<std::string>{} : SplitWidgetArgs(inner);

        // tooltip("...") attaches to previous widget
        if (fn == "tooltip") {
            if (!outWidgets.empty() && !args.empty()) {
                outWidgets.back().tooltip = Unquote(args[0]);
            }
            continue;
        }

        UiWidget w;
        w.symbols = syms;
        w.modFileLabel = modFileLabel;

        if (fn == "header") w.kind = UiWidgetKind::Header;
        else if (fn == "separator") w.kind = UiWidgetKind::Separator;
        else if (fn == "same_line" || fn == "sameline") w.kind = UiWidgetKind::SameLine;
        else if (fn == "spacing") w.kind = UiWidgetKind::Spacing;
        else if (fn == "begin_group") w.kind = UiWidgetKind::BeginGroup;
        else if (fn == "end_group") w.kind = UiWidgetKind::EndGroup;
        else if (fn == "label" || fn == "text") w.kind = UiWidgetKind::Label;
        else if (fn == "checkbox" || fn == "toggle") w.kind = UiWidgetKind::Checkbox;
        else if (fn == "slider_int") { w.kind = UiWidgetKind::SliderInt; w.minVal = 0; w.maxVal = 100; }
        else if (fn == "slider_float") { w.kind = UiWidgetKind::SliderFloat; w.minVal = 0.0; w.maxVal = 10.0; w.fmt = "%.2f"; }
        else if (fn == "input_int") { w.kind = UiWidgetKind::InputInt; w.minVal = -2147483648.0; w.maxVal = 2147483647.0; }
        else if (fn == "input_float") { w.kind = UiWidgetKind::InputFloat; w.minVal = -1e9; w.maxVal = 1e9; w.fmt = "%.3f"; }
        else if (fn == "input_text") { w.kind = UiWidgetKind::InputText; }
        else if (fn == "combo" || fn == "dropdown") { w.kind = UiWidgetKind::Combo; }
        else if (fn == "file_combo" || fn == "file_dropdown") { w.kind = UiWidgetKind::FileCombo; }
        else if (fn == "button") { w.kind = UiWidgetKind::Button; }
        else if (fn == "progress_bar" || fn == "progressbar") { w.kind = UiWidgetKind::ProgressBar; }
        else {
            outError = "unknown widget type '" + fn + "'";
            return false;
        }

        size_t positional = 0;
        for (const auto& a : args) {
            // Check named key=value (outside quotes/brackets/braces)
            size_t eq = std::string::npos;
            int depth = 0;
            bool inQ = false;
            char qch = 0;
            for (size_t k = 0; k < a.size(); ++k) {
                char c = a[k];
                if (inQ) { if (c == '\\' && k + 1 < a.size()) ++k; else if (c == qch) inQ = false; continue; }
                if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                if (c == '(' || c == '[' || c == '{') ++depth;
                else if ((c == ')' || c == ']' || c == '}') && depth > 0) --depth;
                else if (c == '=' && depth == 0 && k + 1 < a.size() && a[k + 1] != '=' && k > 0 &&
                         a[k - 1] != '!' && a[k - 1] != '<' && a[k - 1] != '>') {
                    eq = k;
                    break;
                }
            }

            if (eq != std::string::npos) {
                std::string k = ToLowerAscii(Trim(a.substr(0, eq)));
                std::string v = Trim(a.substr(eq + 1));
                if (k == "var") {
                    std::string vn = Unquote(v);
                    if (!vn.empty() && vn[0] == '$') vn = vn.substr(1);
                    w.binding.kind = UiBinding::Kind::Var;
                    w.binding.varName = ToLowerAscii(vn);
                } else if (k == "mem") {
                    if (!ParseMemoryBinding(v, syms, w.binding, outError)) return false;
                } else if (k == "min") {
                    ParseNamedDouble(v, w.minVal);
                } else if (k == "max") {
                    ParseNamedDouble(v, w.maxVal);
                    if (w.kind == UiWidgetKind::ProgressBar) {
                        if (!vm::CompileExpression(v, w.maxExpr, outError)) return false;
                    }
                } else if (k == "step") {
                    ParseNamedDouble(v, w.step);
                } else if (k == "fmt" || k == "text" || k == "overlay") {
                    w.fmt = Unquote(v);
                } else if (k == "cur" || k == "value") {
                    if (!vm::CompileExpression(v, w.curExpr, outError)) return false;
                } else if (k == "max_expr") {
                    if (!vm::CompileExpression(v, w.maxExpr, outError)) return false;
                } else if (k == "color") {
                    if (!vm::CompileExpression(v, w.colorExpr, outError)) return false;
                } else if (k == "height") {
                    double hv = 0.0;
                    if (ParseNamedDouble(v, hv)) w.barHeight = static_cast<float>(hv);
                } else if (k == "tooltip") {
                    w.tooltip = Unquote(v);
                } else if (k == "reload") {
                    w.reloadOnChange = ParseBoolStr(v, false);
                } else if (k == "freeze") {
                    w.binding.canFreeze = ParseBoolStr(v, false);
                } else if (k == "max_len") {
                    w.binding.maxStrLen = static_cast<size_t>(std::max(4, std::atoi(v.c_str())));
                } else if (k == "same_line") {
                    w.sameLineAfter = ParseBoolStr(v, false);
                } else if (k == "if") {
                    if (!vm::CompileExpression(v, w.visibleIf, outError)) return false;
                } else if (k == "dir") {
                    w.fileDir = Unquote(v);
                } else if (k == "ext") {
                    w.fileExt = Unquote(v);
                } else if (k == "none_label" || k == "none") {
                    w.fileNoneLabel = Unquote(v);
                } else if (k == "options") {
                    std::string optStr = Unquote(v);
                    std::istringstream iss(optStr);
                    std::string item;
                    int64_t idxVal = 0;
                    while (std::getline(iss, item, ',')) {
                        std::string t = Trim(item);
                        size_t colon = t.find(':');
                        if (colon != std::string::npos) {
                            int64_t ev = _strtoi64(Trim(t.substr(0, colon)).c_str(), nullptr, 0);
                            std::string lbl = Trim(t.substr(colon + 1));
                            w.comboValues.push_back(ev);
                            w.comboOptions.push_back(lbl);
                        } else {
                            w.comboValues.push_back(idxVal++);
                            w.comboOptions.push_back(t);
                        }
                    }
                } else if (k == "on_click") {
                    std::string body = Trim(v);
                    if (body.size() >= 2 && body.front() == '{' && body.back() == '}') {
                        body = body.substr(1, body.size() - 2);
                    }
                    if (!vm::CompileProgram(body, w.onClick, outError)) return false;
                    vm::BindProgram(w.onClick, g_vars, &w.symbols);
                }
            } else {
                if (positional == 0) {
                    w.label = Unquote(a);
                } else if (positional == 1 && !a.empty() && a[0] == '$') {
                    w.binding.kind = UiBinding::Kind::Var;
                    w.binding.varName = ToLowerAscii(a.substr(1));
                }
                ++positional;
            }
        }

        outWidgets.push_back(std::move(w));
    }

    return true;
}

namespace {

bool ReadBindingValue(const UiBinding& b, vm::Value& out) {
    if (b.kind == UiBinding::Kind::Var) {
        return g_vars && g_vars->Get(b.varName, out);
    }
    if (b.kind == UiBinding::Kind::Memory) {
        return ReadUiMemory(b, out);
    }
    return false;
}

void WriteBindingValue(UiWidget& w, const vm::Value& val) {
    if (w.binding.kind == UiBinding::Kind::Var && g_vars) {
        g_vars->Set(w.binding.varName, val);
        mod_manager::NotifyVarsChanged();
        std::string origin = w.modFileLabel;
        if (origin.empty()) {
            auto it = g_varOrigins.find(w.binding.varName);
            if (it != g_varOrigins.end()) origin = it->second;
        }
        SaveUserVarOverride(origin, w.binding.varName, val);
        if (w.reloadOnChange) {
            mod_manager::RequestReload();
        }
    } else if (w.binding.kind == UiBinding::Kind::Memory) {
        WriteUiMemory(w.binding, val);
        if (w.binding.isFrozen) {
            w.binding.frozenValue = val;
        }
    }
}

void RenderSingleWidget(UiWidget& w, int widgetIdx) {
    if (!w.visibleIf.empty()) {
        vm::ExecEnv env;
        env.vars = g_vars;
        env.symbols = &w.symbols;
        if (!vm::EvalExpr(w.visibleIf, env).AsBool()) return;
    }

    uikit::PushId(widgetIdx);

    auto attachTooltip = [&]() {
        if (!w.tooltip.empty() && uikit::IsItemHovered()) {
            uikit::SetTooltip(w.tooltip.c_str());
        }
    };

    switch (w.kind) {
        case UiWidgetKind::Header: {
            uikit::Spacing();
            vm::ExecEnv env;
            env.vars = g_vars;
            env.symbols = &w.symbols;
            std::string txt = vm::FormatInterpolated(w.label, env);
            uikit::SeparatorText(txt.c_str());
            break;
        }

        case UiWidgetKind::Separator:
            uikit::Separator();
            break;

        case UiWidgetKind::SameLine:
            uikit::SameLine();
            break;

        case UiWidgetKind::Spacing:
            uikit::Spacing();
            break;

        case UiWidgetKind::BeginGroup:
            uikit::BeginGroup();
            break;

        case UiWidgetKind::EndGroup:
            uikit::EndGroup();
            break;

        case UiWidgetKind::Label: {
            vm::ExecEnv env;
            env.vars = g_vars;
            env.symbols = &w.symbols;
            std::string txt = vm::FormatInterpolated(w.label, env);
            if (!w.colorExpr.empty()) {
                uikit::Color col = uikit::ColorFromHex(static_cast<uint32_t>(vm::EvalExpr(w.colorExpr, env).AsUInt()), 255);
                uikit::TextWrappedColored(col, txt.c_str());
            } else {
                uikit::TextWrapped(txt.c_str());
            }
            attachTooltip();
            break;
        }

        case UiWidgetKind::ProgressBar: {
            vm::ExecEnv env;
            env.vars = g_vars;
            env.symbols = &w.symbols;
            double curV = w.curExpr.empty() ? 0.0 : vm::EvalExpr(w.curExpr, env).AsFloat();
            double maxV = w.maxExpr.empty() ? w.maxVal : vm::EvalExpr(w.maxExpr, env).AsFloat();
            float frac = (maxV > 0.0) ? static_cast<float>(curV / maxV) : 0.0f;
            uikit::Color fillCol = w.colorExpr.empty()
                ? uikit::Color(68, 138, 224, 230)
                : uikit::ColorFromHex(static_cast<uint32_t>(vm::EvalExpr(w.colorExpr, env).AsUInt()), 230);
            if (!w.label.empty()) {
                std::string lbl = vm::FormatInterpolated(w.label, env);
                if (!lbl.empty()) {
                    uikit::TextUnformatted(lbl.c_str());
                }
            }
            std::string ov;
            if (!w.fmt.empty()) {
                ov = vm::FormatInterpolated(w.fmt, env);
            } else {
                char buf[64];
                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%lld / %lld",
                            static_cast<long long>(std::llround(curV)),
                            static_cast<long long>(std::llround(maxV)));
                ov = buf;
            }
            uikit::ProgressBar(frac, ov.c_str(), fillCol, w.barHeight);
            attachTooltip();
            break;
        }

        case UiWidgetKind::Button: {
            if (uikit::Button(w.label.c_str())) {
                if (!w.onClick.empty()) {
                    vm::ExecEnv env;
                    env.vars = g_vars;
                    env.symbols = &w.symbols;
                    vm::ExecProgram(w.onClick, env);
                }
                if (w.reloadOnChange) {
                    mod_manager::RequestReload();
                }
            }
            attachTooltip();
            break;
        }

        case UiWidgetKind::Checkbox: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            bool checked = ok ? cur.AsBool() : false;
            if (!ok) uikit::BeginDisabled();
            if (uikit::Checkbox(w.label.c_str(), &checked)) {
                WriteBindingValue(w, vm::Value::MakeInt(checked ? 1 : 0));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::SliderInt: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            int iv = ok ? static_cast<int>(cur.AsInt()) : 0;
            if (!ok) uikit::BeginDisabled();
            const char* fmt = w.fmt.empty() ? "%d" : w.fmt.c_str();
            if (uikit::SliderInt(w.label.c_str(), &iv, static_cast<int>(w.minVal), static_cast<int>(w.maxVal), fmt)) {
                WriteBindingValue(w, vm::Value::MakeInt(iv));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::SliderFloat: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            float fv = ok ? static_cast<float>(cur.AsFloat()) : 0.0f;
            if (!ok) uikit::BeginDisabled();
            const char* fmt = w.fmt.empty() ? "%.2f" : w.fmt.c_str();
            if (uikit::SliderFloat(w.label.c_str(), &fv, static_cast<float>(w.minVal), static_cast<float>(w.maxVal), fmt)) {
                WriteBindingValue(w, vm::Value::MakeFloat(fv));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::InputInt: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            int iv = ok ? static_cast<int>(cur.AsInt()) : 0;
            if (!ok) uikit::BeginDisabled();
            uikit::SetNextItemWidth(180.0f);
            if (uikit::InputInt(w.label.c_str(), &iv, static_cast<int>(w.step))) {
                int clamped = std::clamp(iv, static_cast<int>(w.minVal), static_cast<int>(w.maxVal));
                WriteBindingValue(w, vm::Value::MakeInt(clamped));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::InputFloat: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            float fv = ok ? static_cast<float>(cur.AsFloat()) : 0.0f;
            if (!ok) uikit::BeginDisabled();
            uikit::SetNextItemWidth(180.0f);
            const char* fmt = w.fmt.empty() ? "%.3f" : w.fmt.c_str();
            if (uikit::InputFloat(w.label.c_str(), &fv, static_cast<float>(w.step), fmt)) {
                double clamped = std::clamp(static_cast<double>(fv), w.minVal, w.maxVal);
                WriteBindingValue(w, vm::Value::MakeFloat(clamped));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::InputText: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            char buf[256] = {};
            if (ok) {
                std::string s = cur.AsString();
                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s", s.c_str());
            }
            if (!ok) uikit::BeginDisabled();
            uikit::SetNextItemWidth(220.0f);
            if (uikit::InputText(w.label.c_str(), buf, sizeof(buf), true)) {
                WriteBindingValue(w, vm::Value::MakeStr(buf));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::Combo: {
            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            int64_t curVal = ok ? cur.AsInt() : 0;
            int selectedIdx = 0;
            for (size_t i = 0; i < w.comboValues.size(); ++i) {
                if (w.comboValues[i] == curVal) {
                    selectedIdx = static_cast<int>(i);
                    break;
                }
            }
            if (!ok) uikit::BeginDisabled();
            uikit::SetNextItemWidth(220.0f);
            int sel = selectedIdx;
            if (uikit::Combo(w.label.c_str(), &sel, w.comboOptions)) {
                size_t idx = static_cast<size_t>(std::max(0, sel));
                int64_t newVal = (idx < w.comboValues.size()) ? w.comboValues[idx] : static_cast<int64_t>(idx);
                WriteBindingValue(w, vm::Value::MakeInt(newVal));
            }
            attachTooltip();
            if (!ok) uikit::EndDisabled();
            break;
        }

        case UiWidgetKind::FileCombo: {
            uint64_t curGen = g_menuOpenGen.load(std::memory_order_acquire);
            if (!w.hasScannedFiles || w.cachedScanGen != curGen) {
                w.cachedFiles = fsutil::ListMatchingFiles(w.fileDir, w.fileExt);
                w.cachedScanGen = curGen;
                w.hasScannedFiles = true;
            }

            vm::Value cur;
            bool ok = ReadBindingValue(w.binding, cur);
            std::string curStr = ok ? cur.AsString() : "";

            std::vector<std::string> items;
            items.reserve(w.cachedFiles.size() + 2);
            items.push_back(w.fileNoneLabel.empty() ? "Default" : w.fileNoneLabel);
            int selectedIdx = 0;
            bool foundCur = curStr.empty();
            for (size_t i = 0; i < w.cachedFiles.size(); ++i) {
                items.push_back(w.cachedFiles[i]);
                if (!curStr.empty() && EqualsIgnoreCase(w.cachedFiles[i], curStr)) {
                    selectedIdx = static_cast<int>(i + 1);
                    foundCur = true;
                }
            }
            if (!foundCur) {
                items.push_back("[Missing] " + curStr);
                selectedIdx = static_cast<int>(items.size() - 1);
            }

            if (!ok) uikit::BeginDisabled();
            uikit::SetNextItemWidth(220.0f);
            int sel = selectedIdx;
            if (uikit::Combo(w.label.c_str(), &sel, items)) {
                if (sel == 0) {
                    WriteBindingValue(w, vm::Value::MakeStr(""));
                } else if (sel >= 1 && static_cast<size_t>(sel - 1) < w.cachedFiles.size()) {
                    WriteBindingValue(w, vm::Value::MakeStr(w.cachedFiles[static_cast<size_t>(sel - 1)]));
                }
            }
            attachTooltip();
            uikit::SameLine();
            if (uikit::Button("Refresh##fc")) {
                w.cachedFiles = fsutil::ListMatchingFiles(w.fileDir, w.fileExt);
                w.cachedScanGen = curGen;
                w.hasScannedFiles = true;
            }
            if (uikit::IsItemHovered()) {
                uikit::SetTooltip("Rescan folder");
            }
            if (!ok) uikit::EndDisabled();
            break;
        }
    }

    if (w.binding.kind == UiBinding::Kind::Memory && w.binding.canFreeze) {
        uikit::SameLine();
        bool frz = w.binding.isFrozen;
        if (uikit::Checkbox("Lock", &frz)) {
            w.binding.isFrozen = frz;
            if (frz) {
                ReadBindingValue(w.binding, w.binding.frozenValue);
            }
        }
    }

    if (w.sameLineAfter) {
        uikit::SameLine();
    }

    uikit::PopId();
}

} // namespace

void RenderModGui(const char* backendName, bool isPopupWindow, bool* outPopupTopmostChanged) {
    if (!g_appearanceLoaded) LoadGuiAppearance();
    if (outPopupTopmostChanged) *outPopupTopmostChanged = false;

    bool wantCloseOverlay = false;
    {
        std::lock_guard<std::recursive_mutex> lock(g_uiMutex);

        uikit::SetUiScale(g_appearance.uiScale);
        uikit::SetWindowAlpha(isPopupWindow ? 1.0f : g_appearance.uiAlpha);

        if (uikit::BeginWindow("TxtModLoader  [F10 to Hide]", isPopupWindow, &wantCloseOverlay)) {
            if (uikit::BeginTabBar("TML_MainTabs")) {
                // 1. Custom [UI] tabs from loaded .txt mods
                for (size_t tIdx = 0; tIdx < g_tabs.size(); ++tIdx) {
                    UiTab& tab = g_tabs[tIdx];
                    if (uikit::BeginTabItem(tab.title.c_str())) {
                        uikit::BeginChild("CustomTabScroll", 0.0f, 0.0f, false);
                        for (size_t wIdx = 0; wIdx < tab.widgets.size(); ++wIdx) {
                            RenderSingleWidget(tab.widgets[wIdx], static_cast<int>(wIdx));
                        }
                        uikit::EndChild();
                        uikit::EndTabItem();
                    }
                }

                // 2. Built-in Mods & Variables tab (always available)
                if (uikit::BeginTabItem("Mods & Variables")) {
                    uikit::Text("Loaded .txt Mods (%zu):", g_loadedMods.size());
                    if (g_loadedMods.empty()) {
                        uikit::TextDisabled("  (No active .txt mods in mods\\)");
                    } else {
                        for (const auto& m : g_loadedMods) {
                            uikit::BulletText(m.c_str());
                        }
                    }

                    uikit::Spacing();
                    if (uikit::Button("Apply & Hot-Reload Patches (F5)")) {
                        mod_manager::RequestReload();
                    }
                    uikit::SameLine();
                    if (uikit::Button("Reset Saved Values")) {
                        ResetAllSavedVarOverrides();
                    }

                    uikit::SeparatorText("Mod Variables ($Vars)");
                    uikit::BeginChild("VarsScroll", 0.0f, 0.0f, true);
                    if (g_vars) {
                        std::vector<std::pair<std::string, vm::Value>> sorted = g_vars->SnapshotAll();
                        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

                        int idx = 0;
                        for (auto& [name, val] : sorted) {
                            uikit::PushId(idx++);
                            std::string label = "$" + name;
                            std::string origin = g_varOrigins.count(name) ? g_varOrigins[name] : "";
                            if (val.kind == vm::Value::Kind::Float) {
                                float fv = static_cast<float>(val.f);
                                uikit::SetNextItemWidth(180.0f);
                                if (uikit::InputFloat(label.c_str(), &fv, 0.1f, "%.3f")) {
                                    vm::Value nv = vm::Value::MakeFloat(fv);
                                    g_vars->Set(name, nv);
                                    mod_manager::NotifyVarsChanged();
                                    SaveUserVarOverride(origin, name, nv);
                                }
                            } else if (val.kind == vm::Value::Kind::Str) {
                                char buf[256] = {};
                                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s", val.s.c_str());
                                uikit::SetNextItemWidth(220.0f);
                                if (uikit::InputText(label.c_str(), buf, sizeof(buf), true)) {
                                    vm::Value nv = vm::Value::MakeStr(buf);
                                    g_vars->Set(name, nv);
                                    mod_manager::NotifyVarsChanged();
                                    SaveUserVarOverride(origin, name, nv);
                                }
                            } else {
                                int iv = static_cast<int>(val.i);
                                uikit::SetNextItemWidth(180.0f);
                                if (uikit::InputInt(label.c_str(), &iv, 1)) {
                                    vm::Value nv = vm::Value::MakeInt(iv);
                                    g_vars->Set(name, nv);
                                    mod_manager::NotifyVarsChanged();
                                    SaveUserVarOverride(origin, name, nv);
                                }
                            }
                            uikit::PopId();
                        }
                    }
                    uikit::EndChild();
                    uikit::EndTabItem();
                }

                // 3. Built-in Diagnostics & Live Log tab
                if (uikit::BeginTabItem("Diagnostics & Log")) {
                    uikit::Text("Backend: %s | Arch: %s | EXE: %s | Active Patches: %zu",
                                backendName ? backendName : "Unknown",
                                TML_ARCH_STR,
                                WideToUtf8(logger::GetExeName()).c_str(),
                                mem::GetActivePatchCount());

                    bool appearanceChanged = false;
                    uikit::SetNextItemWidth(160.0f);
                    if (uikit::SliderFloat("UI Scale", &g_appearance.uiScale, 0.75f, 2.0f, "%.2fx")) {
                        appearanceChanged = true;
                    }
                    if (!isPopupWindow) {
                        uikit::SameLine();
                        uikit::SetNextItemWidth(160.0f);
                        if (uikit::SliderFloat("Opacity", &g_appearance.uiAlpha, 0.45f, 1.0f, "%.2f")) {
                            appearanceChanged = true;
                        }
                    } else {
                        uikit::SameLine();
                        if (uikit::Checkbox("Always On Top", &g_appearance.popupTopmost)) {
                            appearanceChanged = true;
                            if (outPopupTopmostChanged) *outPopupTopmostChanged = true;
                        }
                    }
                    if (appearanceChanged) {
                        SaveGuiAppearance();
                    }

                    if (uikit::Button("Hot-Reload (F5)")) mod_manager::RequestReload();
                    uikit::SameLine();
                    if (uikit::Button("Toggle Console (F9)")) logger::ToggleConsole();
                    uikit::SameLine();
                    if (uikit::Button("Clear Log View")) logger::ClearRecentLines();
                    uikit::SameLine();
                    uikit::Checkbox("Auto-scroll", &g_logAutoScroll);

                    uikit::SetNextItemWidth(260.0f);
                    uikit::InputText("##LogFilter", g_logFilter, sizeof(g_logFilter), false, "Filter log lines...");

                    uikit::BeginChild("LogScroll", 0.0f, 0.0f, true);
                    auto lines = logger::GetRecentLines();
                    std::string filterLow = ToLowerAscii(g_logFilter);
                    for (const auto& ln : lines) {
                        if (!filterLow.empty() && ToLowerAscii(ln).find(filterLow) == std::string::npos) {
                            continue;
                        }
                        uikit::Color col(219, 224, 235, 255);
                        if (ln.find("[ERROR]") != std::string::npos) col = uikit::Color(255, 107, 107, 255);
                        else if (ln.find("[WARN]") != std::string::npos) col = uikit::Color(255, 204, 89, 255);
                        else if (ln.find("[TRACE:") != std::string::npos) col = uikit::Color(115, 230, 255, 255);
                        uikit::TextColored(col, ln.c_str());
                    }
                    uikit::ScrollToBottomIfPinned(g_logAutoScroll);
                    uikit::EndChild();
                    uikit::EndTabItem();
                }

                uikit::EndTabBar();
            }
            uikit::EndWindow();
        }
    }

    if (wantCloseOverlay && !isPopupWindow) {
        tml::gui::ToggleMenu();
    }
}

void TickUiFreezes() {
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    for (auto& tab : g_tabs) {
        for (auto& w : tab.widgets) {
            if (w.binding.kind == UiBinding::Kind::Memory && w.binding.canFreeze && w.binding.isFrozen) {
                WriteUiMemory(w.binding, w.binding.frozenValue);
            }
        }
    }
}

void NotifyMenuOpened() {
    g_menuOpenGen.fetch_add(1, std::memory_order_acq_rel);
}

bool HasVisibleHud() {
    if (!g_hasAnyHudRegistered.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    for (const auto& sec : g_huds) {
        if (sec.visibleIf.empty()) return true;
        vm::ExecEnv env;
        env.vars = g_vars;
        env.symbols = &sec.symbols;
        if (vm::EvalExpr(sec.visibleIf, env).AsBool()) return true;
    }
    return false;
}

void RenderHudOverlays() {
    if (!g_hasAnyHudRegistered.load(std::memory_order_acquire)) {
        return;
    }
    if (!g_appearanceLoaded) LoadGuiAppearance();
    std::lock_guard<std::recursive_mutex> lock(g_uiMutex);
    uikit::SetUiScale(g_appearance.uiScale);
    for (auto& sec : g_huds) {
        vm::ExecEnv env;
        env.vars = g_vars;
        env.symbols = &sec.symbols;
        if (!sec.visibleIf.empty() && !vm::EvalExpr(sec.visibleIf, env).AsBool()) {
            continue;
        }
        int corner = sec.cornerExpr.empty() ? 1 : static_cast<int>(vm::EvalExpr(sec.cornerExpr, env).AsInt());
        if (uikit::BeginHudPanel(sec.name.c_str(), corner, sec.alpha, sec.width)) {
            for (size_t wIdx = 0; wIdx < sec.widgets.size(); ++wIdx) {
                RenderSingleWidget(sec.widgets[wIdx], static_cast<int>(wIdx));
            }
            uikit::EndHudPanel();
        }
    }
}

} // namespace tml::ui
