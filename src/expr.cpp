#include "expr.h"
#include "audio_engine.h"
#include "fs_utils.h"
#include "logger.h"
#include "mod_manager.h"

namespace tml::gui {
bool ToggleMenu();
}

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <sstream>

namespace tml::vm {

std::string Value::AsString() const {
    if (kind == Kind::Str) return s;
    char buf[64];
    if (kind == Kind::Float) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6g", f);
        return buf;
    }
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%lld", static_cast<long long>(i));
    return buf;
}

namespace {

void SyncSlotFromValue(VarLiveSlot* slot, const Value& v) {
    if (!slot) return;
    if (v.kind == Value::Kind::Float) {
        double dv = v.f;
        float fv = static_cast<float>(dv);
        uint32_t f32b = 0;
        uint64_t f64b = 0;
        std::memcpy(&f32b, &fv, 4);
        std::memcpy(&f64b, &dv, 8);
        slot->iVal.store(static_cast<int64_t>(dv), std::memory_order_relaxed);
        slot->f32Bits.store(f32b, std::memory_order_relaxed);
        slot->f64Bits.store(f64b, std::memory_order_relaxed);
        slot->primary.store(static_cast<uint64_t>(f32b), std::memory_order_relaxed);
        slot->isDouble.store(v.isDouble ? 1 : 0, std::memory_order_relaxed);
        slot->kind.store(1, std::memory_order_release);
    } else if (v.kind == Value::Kind::Str) {
        slot->iVal.store(0, std::memory_order_relaxed);
        slot->f32Bits.store(0, std::memory_order_relaxed);
        slot->f64Bits.store(0, std::memory_order_relaxed);
        slot->primary.store(0, std::memory_order_relaxed);
        slot->isDouble.store(0, std::memory_order_relaxed);
        slot->kind.store(2, std::memory_order_release);
    } else {
        int64_t iv = v.i;
        float fv = static_cast<float>(iv);
        double dv = static_cast<double>(iv);
        uint32_t f32b = 0;
        uint64_t f64b = 0;
        std::memcpy(&f32b, &fv, 4);
        std::memcpy(&f64b, &dv, 8);
        slot->iVal.store(iv, std::memory_order_relaxed);
        slot->f32Bits.store(f32b, std::memory_order_relaxed);
        slot->f64Bits.store(f64b, std::memory_order_relaxed);
        slot->primary.store(static_cast<uint64_t>(iv), std::memory_order_relaxed);
        slot->isDouble.store(0, std::memory_order_relaxed);
        slot->kind.store(0, std::memory_order_release);
    }
}

bool ReadSlotFast(const VarLiveSlot* slot, Value& out) {
    if (!slot) return false;
    uint8_t k = slot->kind.load(std::memory_order_acquire);
    if (k == 0) {
        out = Value::MakeInt(slot->iVal.load(std::memory_order_relaxed));
        return true;
    }
    if (k == 1) {
        uint64_t f64b = slot->f64Bits.load(std::memory_order_relaxed);
        double dv = 0.0;
        std::memcpy(&dv, &f64b, 8);
        out = slot->isDouble.load(std::memory_order_relaxed) ? Value::MakeDouble(dv) : Value::MakeFloat(dv);
        return true;
    }
    return false;
}

VarLiveSlot* AllocSlotLocked(
    std::unordered_map<std::string, VarLiveSlot*>& slots,
    const std::string& low,
    const Value* initVal) {
    auto it = slots.find(low);
    if (it != slots.end()) return it->second;
    uint8_t* memPtr = mem::AllocDataNear(mem::GetExeBase(), sizeof(VarLiveSlot));
    VarLiveSlot* slot = memPtr ? new (memPtr) VarLiveSlot() : new VarLiveSlot();
    if (initVal) {
        SyncSlotFromValue(slot, *initVal);
    }
    slots[low] = slot;
    return slot;
}

} // namespace

void VarStore::Clear() {
    std::lock_guard<std::mutex> lock(mutex);
    globals.clear();
    Value zero = Value::MakeInt(0);
    for (auto& kv : slots) {
        SyncSlotFromValue(kv.second, zero);
    }
    changeEpoch.fetch_add(1, std::memory_order_release);
}

void VarStore::Set(const std::string& name, const Value& v) {
    std::lock_guard<std::mutex> lock(mutex);
    std::string low = ToLowerAscii(name);
    globals[low] = v;
    VarLiveSlot* slot = AllocSlotLocked(slots, low, nullptr);
    SyncSlotFromValue(slot, v);
    changeEpoch.fetch_add(1, std::memory_order_release);
}

bool VarStore::Get(const std::string& name, Value& out) {
    std::lock_guard<std::mutex> lock(mutex);
    std::string low = ToLowerAscii(name);
    auto sit = slots.find(low);
    if (sit != slots.end() && ReadSlotFast(sit->second, out)) {
        return globals.find(low) != globals.end() || out.i != 0 || out.kind != Value::Kind::Int;
    }
    auto it = globals.find(low);
    if (it == globals.end()) return false;
    out = it->second;
    return true;
}

VarLiveSlot* VarStore::GetOrCreateSlot(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex);
    std::string low = ToLowerAscii(name);
    auto it = globals.find(low);
    return AllocSlotLocked(slots, low, (it != globals.end()) ? &it->second : nullptr);
}

VarLiveSlot* VarStore::FindSlot(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = slots.find(ToLowerAscii(name));
    return (it != slots.end()) ? it->second : nullptr;
}

std::vector<std::pair<std::string, Value>> VarStore::SnapshotAll() {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::pair<std::string, Value>> out;
    out.reserve(globals.size());
    for (const auto& kv : globals) {
        Value v = kv.second;
        auto sit = slots.find(kv.first);
        if (sit != slots.end()) {
            Value liveV;
            if (ReadSlotFast(sit->second, liveV)) {
                v = liveV;
            }
        }
        out.emplace_back(kv.first, std::move(v));
    }
    return out;
}

// ============================================================================
// Lexer & Recursive-Descent Compiler
// ============================================================================
namespace {

enum class TokKind {
    Eof,
    Ident,
    Var,    // $name
    Sym,    // @name
    Int,
    Float,
    Str,
    LParen, RParen,
    LBracket, RBracket,
    LBrace, RBrace,
    Comma,
    Semi,
    Assign,       // =
    AddAssign,    // +=
    SubAssign,    // -=
    MulAssign,    // *=
    DivAssign,    // /=
    OrAssign,     // |=
    AndAssign,    // &=
    XorAssign,    // ^=
    Plus, Minus, Star, Slash, Percent,
    Tilde, Bang,
    Amp, Pipe, Caret,
    Shl, Shr,
    AndAnd, OrOr,
    Eq, Ne, Lt, Le, Gt, Ge,
    KwIf, KwElse, KwWhile, KwReturn, KwTrue, KwFalse,
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;
    int64_t iVal = 0;
    double fVal = 0.0;
    size_t line = 1;
};

std::vector<Token> Tokenize(const std::string& src, std::string& outErr) {
    std::vector<Token> toks;
    size_t i = 0;
    size_t line = 1;
    while (i < src.size()) {
        char c = src[i];
        if (c == '\n') { ++line; ++i; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }

        // Comments: //, #, ;? Wait: ; is a statement separator in expressions! Only // and # are comments inside expressions.
        if (c == '#') {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') ++line;
                ++i;
            }
            if (i + 1 < src.size()) i += 2;
            continue;
        }

        // String literal
        if (c == '"' || c == '\'') {
            char q = c;
            ++i;
            std::string s;
            while (i < src.size() && src[i] != q) {
                if (src[i] == '\n') ++line;
                if (src[i] == '\\' && i + 1 < src.size()) {
                    char n = src[i + 1];
                    if (n == 'n') { s.push_back('\n'); i += 2; continue; }
                    if (n == 'r') { s.push_back('\r'); i += 2; continue; }
                    if (n == 't') { s.push_back('\t'); i += 2; continue; }
                    s.push_back(n);
                    i += 2;
                    continue;
                }
                s.push_back(src[i++]);
            }
            if (i >= src.size()) {
                outErr = "unterminated string literal";
                return {};
            }
            ++i;
            toks.push_back({TokKind::Str, s, 0, 0.0, line});
            continue;
        }

        // Numbers
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t start = i;
            bool isHex = (c == '0' && i + 1 < src.size() && (src[i + 1] == 'x' || src[i + 1] == 'X'));
            bool isFloat = false;
            if (isHex) {
                i += 2;
                while (i < src.size() && std::isxdigit(static_cast<unsigned char>(src[i]))) ++i;
            } else {
                while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                if (i < src.size() && src[i] == '.' && i + 1 < src.size() && std::isdigit(static_cast<unsigned char>(src[i + 1]))) {
                    isFloat = true;
                    ++i;
                    while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
                if (i < src.size() && (src[i] == 'f' || src[i] == 'F')) {
                    isFloat = true;
                    ++i;
                }
            }
            std::string raw = src.substr(start, i - start);
            if (isFloat) {
                double fv = std::strtod(raw.c_str(), nullptr);
                toks.push_back({TokKind::Float, raw, 0, fv, line});
            } else {
                uint64_t uv = _strtoui64(raw.c_str(), nullptr, 0);
                toks.push_back({TokKind::Int, raw, static_cast<int64_t>(uv), 0.0, line});
            }
            continue;
        }

        // $Var or @Symbol or Identifier
        if (c == '$' || c == '@' || std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            char prefix = c;
            size_t start = i;
            if (c == '$' || c == '@') ++i;
            while (i < src.size() && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_' ||
                                      (prefix == '@' && src[i] == ':'))) {
                ++i;
            }
            std::string ident = src.substr(start, i - start);
            if (prefix == '$') {
                toks.push_back({TokKind::Var, ToLowerAscii(ident.substr(1)), 0, 0.0, line});
            } else if (prefix == '@') {
                toks.push_back({TokKind::Sym, ToLowerAscii(ident.substr(1)), 0, 0.0, line});
            } else {
                std::string low = ToLowerAscii(ident);
                if (low == "if") toks.push_back({TokKind::KwIf, low, 0, 0.0, line});
                else if (low == "else") toks.push_back({TokKind::KwElse, low, 0, 0.0, line});
                else if (low == "while") toks.push_back({TokKind::KwWhile, low, 0, 0.0, line});
                else if (low == "return") toks.push_back({TokKind::KwReturn, low, 0, 0.0, line});
                else if (low == "true") toks.push_back({TokKind::KwTrue, low, 1, 0.0, line});
                else if (low == "false") toks.push_back({TokKind::KwFalse, low, 0, 0.0, line});
                else toks.push_back({TokKind::Ident, low, 0, 0.0, line});
            }
            continue;
        }

        // Multi-char operators
        std::string two = (i + 1 < src.size()) ? src.substr(i, 2) : "";
        if (two == "+=") { toks.push_back({TokKind::AddAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "-=") { toks.push_back({TokKind::SubAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "*=") { toks.push_back({TokKind::MulAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "/=") { toks.push_back({TokKind::DivAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "|=") { toks.push_back({TokKind::OrAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "&=") { toks.push_back({TokKind::AndAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "^=") { toks.push_back({TokKind::XorAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "<<") { toks.push_back({TokKind::Shl, two, 0, 0.0, line}); i += 2; continue; }
        if (two == ">>") { toks.push_back({TokKind::Shr, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "&&") { toks.push_back({TokKind::AndAnd, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "||") { toks.push_back({TokKind::OrOr, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "==") { toks.push_back({TokKind::Eq, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "!=") { toks.push_back({TokKind::Ne, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "<=") { toks.push_back({TokKind::Le, two, 0, 0.0, line}); i += 2; continue; }
        if (two == ">=") { toks.push_back({TokKind::Ge, two, 0, 0.0, line}); i += 2; continue; }

        ++i;
        switch (c) {
            case '(': toks.push_back({TokKind::LParen, "(", 0, 0.0, line}); break;
            case ')': toks.push_back({TokKind::RParen, ")", 0, 0.0, line}); break;
            case '[': toks.push_back({TokKind::LBracket, "[", 0, 0.0, line}); break;
            case ']': toks.push_back({TokKind::RBracket, "]", 0, 0.0, line}); break;
            case '{': toks.push_back({TokKind::LBrace, "{", 0, 0.0, line}); break;
            case '}': toks.push_back({TokKind::RBrace, "}", 0, 0.0, line}); break;
            case ',': toks.push_back({TokKind::Comma, ",", 0, 0.0, line}); break;
            case ';': toks.push_back({TokKind::Semi, ";", 0, 0.0, line}); break;
            case '=': toks.push_back({TokKind::Assign, "=", 0, 0.0, line}); break;
            case '+': toks.push_back({TokKind::Plus, "+", 0, 0.0, line}); break;
            case '-': toks.push_back({TokKind::Minus, "-", 0, 0.0, line}); break;
            case '*': toks.push_back({TokKind::Star, "*", 0, 0.0, line}); break;
            case '/': toks.push_back({TokKind::Slash, "/", 0, 0.0, line}); break;
            case '%': toks.push_back({TokKind::Percent, "%", 0, 0.0, line}); break;
            case '~': toks.push_back({TokKind::Tilde, "~", 0, 0.0, line}); break;
            case '!': toks.push_back({TokKind::Bang, "!", 0, 0.0, line}); break;
            case '&': toks.push_back({TokKind::Amp, "&", 0, 0.0, line}); break;
            case '|': toks.push_back({TokKind::Pipe, "|", 0, 0.0, line}); break;
            case '^': toks.push_back({TokKind::Caret, "^", 0, 0.0, line}); break;
            case '<': toks.push_back({TokKind::Lt, "<", 0, 0.0, line}); break;
            case '>': toks.push_back({TokKind::Gt, ">", 0, 0.0, line}); break;
            default: {
                char buf[64];
                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "unexpected character '%c' on line %zu", c, line);
                outErr = buf;
                return {};
            }
        }
    }
    toks.push_back({TokKind::Eof, "", 0, 0.0, line});
    return toks;
}

enum class MemType : uint8_t {
    U8, I8, U16, I16, U32, I32, U64, I64, F32, F64, Ptr
};

bool ParseMemTypeName(const std::string& s, MemType& out) {
    if (s == "u8") { out = MemType::U8; return true; }
    if (s == "i8") { out = MemType::I8; return true; }
    if (s == "u16") { out = MemType::U16; return true; }
    if (s == "i16") { out = MemType::I16; return true; }
    if (s == "u32") { out = MemType::U32; return true; }
    if (s == "i32") { out = MemType::I32; return true; }
    if (s == "u64") { out = MemType::U64; return true; }
    if (s == "i64") { out = MemType::I64; return true; }
    if (s == "f32") { out = MemType::F32; return true; }
    if (s == "f64") { out = MemType::F64; return true; }
    if (s == "ptr") { out = MemType::Ptr; return true; }
    return false;
}

enum class RegId : uint8_t {
    None = 0,
    Rax, Rbx, Rcx, Rdx, Rsi, Rdi, Rbp, Rsp,
    R8, R9, R10, R11, R12, R13, R14, R15,
    Eax, Ebx, Ecx, Edx, Esi, Edi, Ebp, Esp,
    R8d, R9d, R10d, R11d, R12d, R13d, R14d, R15d,
    Arg1, Arg2, Arg3, Arg4, Arg5, Arg6, Arg7, Arg8,
    Farg1, Farg2, Farg3, Farg4, Farg5, Farg6, Farg7, Farg8,
    Xmm0, Xmm1, Xmm2, Xmm3, Xmm4, Xmm5, Xmm6, Xmm7,
    Xmm8, Xmm9, Xmm10, Xmm11, Xmm12, Xmm13, Xmm14, Xmm15,
    Ret, Iret, Fret, Dret, FpuRet,
    Caller, Exe,
};

enum class BuiltinId : uint8_t {
    Unknown = 0,
    Select, Pick, Va,
    Min, Max, Clamp, Abs, Round, Floor, Ceil,
    Int, UInt, Float, Double,
    IsReadable, Str, WStr, StrEq, StrIContains, StrIEq, StrLen, StrConcat, StrFmt,
    FileExists, DirCount, DirEntry,
    AudioPlay, AudioStop, AudioPause, AudioResume, AudioSetVolume, AudioIsPlaying,
    TickMs, Buf, Alloc, Memcpy, Memset, Memcmp, WriteHex, WriteStr,
    Call, FCall, DCall,
    ReturnVal, FReturnVal, DReturnVal,
    SkipOriginal, Jump, Beep, Log, ReloadMods, ToggleGui,
};

RegId ParseRegId(const std::string& name) {
    if (name == "rax") return RegId::Rax;
    if (name == "rbx") return RegId::Rbx;
    if (name == "rcx") return RegId::Rcx;
    if (name == "rdx") return RegId::Rdx;
    if (name == "rsi") return RegId::Rsi;
    if (name == "rdi") return RegId::Rdi;
    if (name == "rbp") return RegId::Rbp;
    if (name == "rsp") return RegId::Rsp;
    if (name == "r8") return RegId::R8;
    if (name == "r9") return RegId::R9;
    if (name == "r10") return RegId::R10;
    if (name == "r11") return RegId::R11;
    if (name == "r12") return RegId::R12;
    if (name == "r13") return RegId::R13;
    if (name == "r14") return RegId::R14;
    if (name == "r15") return RegId::R15;
    if (name == "eax") return RegId::Eax;
    if (name == "ebx") return RegId::Ebx;
    if (name == "ecx") return RegId::Ecx;
    if (name == "edx") return RegId::Edx;
    if (name == "esi") return RegId::Esi;
    if (name == "edi") return RegId::Edi;
    if (name == "ebp") return RegId::Ebp;
    if (name == "esp") return RegId::Esp;
    if (name == "r8d") return RegId::R8d;
    if (name == "r9d") return RegId::R9d;
    if (name == "r10d") return RegId::R10d;
    if (name == "r11d") return RegId::R11d;
    if (name == "r12d") return RegId::R12d;
    if (name == "r13d") return RegId::R13d;
    if (name == "r14d") return RegId::R14d;
    if (name == "r15d") return RegId::R15d;
    if (name == "arg1") return RegId::Arg1;
    if (name == "arg2") return RegId::Arg2;
    if (name == "arg3") return RegId::Arg3;
    if (name == "arg4") return RegId::Arg4;
    if (name == "arg5") return RegId::Arg5;
    if (name == "arg6") return RegId::Arg6;
    if (name == "arg7") return RegId::Arg7;
    if (name == "arg8") return RegId::Arg8;
    if (name == "farg1") return RegId::Farg1;
    if (name == "farg2") return RegId::Farg2;
    if (name == "farg3") return RegId::Farg3;
    if (name == "farg4") return RegId::Farg4;
    if (name == "farg5") return RegId::Farg5;
    if (name == "farg6") return RegId::Farg6;
    if (name == "farg7") return RegId::Farg7;
    if (name == "farg8") return RegId::Farg8;
    if (name == "xmm0") return RegId::Xmm0;
    if (name == "xmm1") return RegId::Xmm1;
    if (name == "xmm2") return RegId::Xmm2;
    if (name == "xmm3") return RegId::Xmm3;
    if (name == "xmm4") return RegId::Xmm4;
    if (name == "xmm5") return RegId::Xmm5;
    if (name == "xmm6") return RegId::Xmm6;
    if (name == "xmm7") return RegId::Xmm7;
    if (name == "xmm8") return RegId::Xmm8;
    if (name == "xmm9") return RegId::Xmm9;
    if (name == "xmm10") return RegId::Xmm10;
    if (name == "xmm11") return RegId::Xmm11;
    if (name == "xmm12") return RegId::Xmm12;
    if (name == "xmm13") return RegId::Xmm13;
    if (name == "xmm14") return RegId::Xmm14;
    if (name == "xmm15") return RegId::Xmm15;
    if (name == "ret") return RegId::Ret;
    if (name == "iret") return RegId::Iret;
    if (name == "fret") return RegId::Fret;
    if (name == "dret") return RegId::Dret;
    if (name == "fpu_ret") return RegId::FpuRet;
    if (name == "caller") return RegId::Caller;
    if (name == "exe") return RegId::Exe;
    return RegId::None;
}

BuiltinId ParseBuiltinId(const std::string& name) {
    if (name == "select") return BuiltinId::Select;
    if (name == "pick") return BuiltinId::Pick;
    if (name == "va") return BuiltinId::Va;
    if (name == "min") return BuiltinId::Min;
    if (name == "max") return BuiltinId::Max;
    if (name == "clamp") return BuiltinId::Clamp;
    if (name == "abs") return BuiltinId::Abs;
    if (name == "round") return BuiltinId::Round;
    if (name == "floor") return BuiltinId::Floor;
    if (name == "ceil") return BuiltinId::Ceil;
    if (name == "int" || name == "i32" || name == "i64") return BuiltinId::Int;
    if (name == "uint" || name == "u32" || name == "u64") return BuiltinId::UInt;
    if (name == "float" || name == "f32") return BuiltinId::Float;
    if (name == "double" || name == "f64") return BuiltinId::Double;
    if (name == "is_readable") return BuiltinId::IsReadable;
    if (name == "str") return BuiltinId::Str;
    if (name == "wstr") return BuiltinId::WStr;
    if (name == "str_eq") return BuiltinId::StrEq;
    if (name == "str_icontains") return BuiltinId::StrIContains;
    if (name == "str_ieq") return BuiltinId::StrIEq;
    if (name == "str_len") return BuiltinId::StrLen;
    if (name == "str_concat") return BuiltinId::StrConcat;
    if (name == "str_fmt") return BuiltinId::StrFmt;
    if (name == "file_exists") return BuiltinId::FileExists;
    if (name == "dir_count") return BuiltinId::DirCount;
    if (name == "dir_entry") return BuiltinId::DirEntry;
    if (name == "audio_play") return BuiltinId::AudioPlay;
    if (name == "audio_stop") return BuiltinId::AudioStop;
    if (name == "audio_pause") return BuiltinId::AudioPause;
    if (name == "audio_resume") return BuiltinId::AudioResume;
    if (name == "audio_set_volume") return BuiltinId::AudioSetVolume;
    if (name == "audio_is_playing") return BuiltinId::AudioIsPlaying;
    if (name == "tick_ms") return BuiltinId::TickMs;
    if (name == "buf") return BuiltinId::Buf;
    if (name == "alloc") return BuiltinId::Alloc;
    if (name == "memcpy") return BuiltinId::Memcpy;
    if (name == "memset") return BuiltinId::Memset;
    if (name == "memcmp") return BuiltinId::Memcmp;
    if (name == "write_hex") return BuiltinId::WriteHex;
    if (name == "write_str") return BuiltinId::WriteStr;
    if (name == "call") return BuiltinId::Call;
    if (name == "fcall") return BuiltinId::FCall;
    if (name == "dcall") return BuiltinId::DCall;
    if (name == "return_val") return BuiltinId::ReturnVal;
    if (name == "freturn_val") return BuiltinId::FReturnVal;
    if (name == "dreturn_val") return BuiltinId::DReturnVal;
    if (name == "skip_original") return BuiltinId::SkipOriginal;
    if (name == "jump") return BuiltinId::Jump;
    if (name == "beep") return BuiltinId::Beep;
    if (name == "log") return BuiltinId::Log;
    if (name == "reload_mods") return BuiltinId::ReloadMods;
    if (name == "toggle_gui") return BuiltinId::ToggleGui;
    return BuiltinId::Unknown;
}

} // namespace

struct CompiledTemplate {
    struct Segment {
        bool isExpr = false;
        std::string text; // literal text OR format specifier
        int32_t argIdx = -1;
        CompiledExpr expr;
    };
    std::vector<Segment> segments;
};

struct ExprNode {
    enum class Kind {
        Literal,
        Var,       // $name
        VarAddr,   // &$name
        Sym,       // @name
        Ident,     // register, arg1..arg8, farg1..4, ret, fret, caller, exe, local
        MemDeref,  // u32[addr]
        Unary,
        Binary,
        BuiltinCall,
    };
    Kind kind = Kind::Literal;
    Value lit;
    std::string name;
    MemType memType = MemType::U32;
    TokKind op = TokKind::Eof;
    std::shared_ptr<ExprNode> lhs;
    std::shared_ptr<ExprNode> rhs;
    std::vector<std::shared_ptr<ExprNode>> args;

    // Pre-bound fast-path metadata
    RegId regId = RegId::None;
    BuiltinId builtinId = BuiltinId::Unknown;
    int32_t localSlot = -1;
    VarLiveSlot* varSlot = nullptr;
    bool hasResolvedSym = false;
    uintptr_t resolvedSymAddr = 0;
    std::shared_ptr<CompiledTemplate> compiledLogTmpl;
};

struct StmtNode {
    enum class Kind {
        AssignLVal, // target + optional index expr
        ExprCall,
        If,
        While,
        Return,
    };
    Kind kind = Kind::ExprCall;
    // AssignLVal
    enum class LValKind { GlobalVar, LocalOrReg, MemDeref };
    LValKind lvalKind = LValKind::LocalOrReg;
    std::string lvalName;
    MemType memType = MemType::U32;
    TokKind assignOp = TokKind::Assign;
    std::shared_ptr<ExprNode> addrExpr;
    std::shared_ptr<ExprNode> valueExpr;
    // If / While
    std::shared_ptr<ExprNode> condExpr;
    std::vector<std::shared_ptr<StmtNode>> thenBody;
    std::vector<std::shared_ptr<StmtNode>> elseBody;

    // Pre-bound fast-path metadata
    RegId lvalRegId = RegId::None;
    int32_t lvalLocalSlot = -1;
    VarLiveSlot* lvalVarSlot = nullptr;
};

namespace {

class Parser {
public:
    explicit Parser(std::vector<Token> toks) : toks_(std::move(toks)) {}

    std::string error;

    const Token& Peek(size_t ahead = 0) const {
        if (pos_ + ahead >= toks_.size()) return toks_.back();
        return toks_[pos_ + ahead];
    }
    const Token& Advance() {
        const Token& t = Peek();
        if (pos_ + 1 < toks_.size()) ++pos_;
        return t;
    }
    bool Match(TokKind k) {
        if (Peek().kind == k) { Advance(); return true; }
        return false;
    }

    std::shared_ptr<ExprNode> ParseExpr() { return ParseOr(); }

    bool ParseProgramStmts(std::vector<std::shared_ptr<StmtNode>>& outStmts, bool stopOnRBrace) {
        while (Peek().kind != TokKind::Eof) {
            if (stopOnRBrace && Peek().kind == TokKind::RBrace) {
                return true;
            }
            while (Match(TokKind::Semi)) {}
            if (Peek().kind == TokKind::Eof || (stopOnRBrace && Peek().kind == TokKind::RBrace)) break;
            auto st = ParseStmt();
            if (!st) return false;
            outStmts.push_back(st);
            while (Match(TokKind::Semi)) {}
        }
        return true;
    }

private:
    std::vector<Token> toks_;
    size_t pos_ = 0;

    std::shared_ptr<ExprNode> MakeErr(const std::string& msg) {
        if (error.empty()) {
            char buf[256];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "line %zu: %s", Peek().line, msg.c_str());
            error = buf;
        }
        return nullptr;
    }

    static bool IsAssignTok(TokKind k) {
        return k == TokKind::Assign || k == TokKind::AddAssign || k == TokKind::SubAssign ||
               k == TokKind::MulAssign || k == TokKind::DivAssign || k == TokKind::OrAssign ||
               k == TokKind::AndAssign || k == TokKind::XorAssign;
    }

    std::shared_ptr<StmtNode> ParseStmt() {
        if (Match(TokKind::KwIf)) {
            if (!Match(TokKind::LParen)) { MakeErr("expected '(' after if"); return nullptr; }
            auto cond = ParseExpr();
            if (!cond) return nullptr;
            if (!Match(TokKind::RParen)) { MakeErr("expected ')' after if condition"); return nullptr; }
            if (!Match(TokKind::LBrace)) { MakeErr("expected '{' for if body"); return nullptr; }
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::If;
            st->condExpr = cond;
            if (!ParseProgramStmts(st->thenBody, true)) return nullptr;
            if (!Match(TokKind::RBrace)) { MakeErr("expected '}' after if body"); return nullptr; }
            if (Match(TokKind::KwElse)) {
                if (Peek().kind == TokKind::KwIf) {
                    auto nested = ParseStmt();
                    if (!nested) return nullptr;
                    st->elseBody.push_back(nested);
                } else {
                    if (!Match(TokKind::LBrace)) { MakeErr("expected '{' after else"); return nullptr; }
                    if (!ParseProgramStmts(st->elseBody, true)) return nullptr;
                    if (!Match(TokKind::RBrace)) { MakeErr("expected '}' after else body"); return nullptr; }
                }
            }
            return st;
        }

        if (Match(TokKind::KwWhile)) {
            if (!Match(TokKind::LParen)) { MakeErr("expected '(' after while"); return nullptr; }
            auto cond = ParseExpr();
            if (!cond) return nullptr;
            if (!Match(TokKind::RParen)) { MakeErr("expected ')' after while condition"); return nullptr; }
            if (!Match(TokKind::LBrace)) { MakeErr("expected '{' for while body"); return nullptr; }
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::While;
            st->condExpr = cond;
            if (!ParseProgramStmts(st->thenBody, true)) return nullptr;
            if (!Match(TokKind::RBrace)) { MakeErr("expected '}' after while body"); return nullptr; }
            return st;
        }

        if (Peek().kind == TokKind::KwReturn) {
            Token retTok = Advance();
            const Token& next = Peek();
            if (next.kind == TokKind::LParen ||
                (next.kind != TokKind::Eof && next.kind != TokKind::RBrace &&
                 next.kind != TokKind::Semi && next.line == retTok.line)) {
                MakeErr("bare 'return' exits only the script block and takes no value; use return_val(x), freturn_val(x), or dreturn_val(x) to return early from a hooked function");
                return nullptr;
            }
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::Return;
            return st;
        }

        // Check assignment targets: $var = ..., ident = ..., memtype[addr] = ...
        if (Peek().kind == TokKind::Var && IsAssignTok(Peek(1).kind)) {
            std::string name = Advance().text;
            TokKind op = Advance().kind;
            auto val = ParseExpr();
            if (!val) return nullptr;
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::AssignLVal;
            st->lvalKind = StmtNode::LValKind::GlobalVar;
            st->lvalName = name;
            st->assignOp = op;
            st->valueExpr = val;
            return st;
        }

        if (Peek().kind == TokKind::Ident && IsAssignTok(Peek(1).kind)) {
            std::string name = Advance().text;
            TokKind op = Advance().kind;
            auto val = ParseExpr();
            if (!val) return nullptr;
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::AssignLVal;
            st->lvalKind = StmtNode::LValKind::LocalOrReg;
            st->lvalName = name;
            st->assignOp = op;
            st->valueExpr = val;
            return st;
        }

        MemType mt = MemType::U32;
        if (Peek().kind == TokKind::Ident && ParseMemTypeName(Peek().text, mt) && Peek(1).kind == TokKind::LBracket) {
            size_t savePos = pos_;
            Advance(); // type
            Advance(); // '['
            auto addr = ParseExpr();
            if (addr && Match(TokKind::RBracket) && IsAssignTok(Peek().kind)) {
                TokKind op = Advance().kind;
                auto val = ParseExpr();
                if (!val) return nullptr;
                auto st = std::make_shared<StmtNode>();
                st->kind = StmtNode::Kind::AssignLVal;
                st->lvalKind = StmtNode::LValKind::MemDeref;
                st->memType = mt;
                st->assignOp = op;
                st->addrExpr = addr;
                st->valueExpr = val;
                return st;
            }
            pos_ = savePos;
            error.clear();
        }

        // Standalone expression / call statement
        auto expr = ParseExpr();
        if (!expr) return nullptr;
        auto st = std::make_shared<StmtNode>();
        st->kind = StmtNode::Kind::ExprCall;
        st->valueExpr = expr;
        return st;
    }

    std::shared_ptr<ExprNode> ParseOr() {
        auto left = ParseAnd();
        while (left && Peek().kind == TokKind::OrOr) {
            TokKind op = Advance().kind;
            auto right = ParseAnd();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseAnd() {
        auto left = ParseBitOr();
        while (left && Peek().kind == TokKind::AndAnd) {
            TokKind op = Advance().kind;
            auto right = ParseBitOr();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseBitOr() {
        auto left = ParseBitXor();
        while (left && Peek().kind == TokKind::Pipe) {
            TokKind op = Advance().kind;
            auto right = ParseBitXor();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseBitXor() {
        auto left = ParseBitAnd();
        while (left && Peek().kind == TokKind::Caret) {
            TokKind op = Advance().kind;
            auto right = ParseBitAnd();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseBitAnd() {
        auto left = ParseEq();
        while (left && Peek().kind == TokKind::Amp) {
            TokKind op = Advance().kind;
            auto right = ParseEq();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseEq() {
        auto left = ParseRel();
        while (left && (Peek().kind == TokKind::Eq || Peek().kind == TokKind::Ne)) {
            TokKind op = Advance().kind;
            auto right = ParseRel();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseRel() {
        auto left = ParseShift();
        while (left && (Peek().kind == TokKind::Lt || Peek().kind == TokKind::Le ||
                        Peek().kind == TokKind::Gt || Peek().kind == TokKind::Ge)) {
            TokKind op = Advance().kind;
            auto right = ParseShift();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseShift() {
        auto left = ParseAdd();
        while (left && (Peek().kind == TokKind::Shl || Peek().kind == TokKind::Shr)) {
            TokKind op = Advance().kind;
            auto right = ParseAdd();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseAdd() {
        auto left = ParseMul();
        while (left && (Peek().kind == TokKind::Plus || Peek().kind == TokKind::Minus)) {
            TokKind op = Advance().kind;
            auto right = ParseMul();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseMul() {
        auto left = ParseUnary();
        while (left && (Peek().kind == TokKind::Star || Peek().kind == TokKind::Slash || Peek().kind == TokKind::Percent)) {
            TokKind op = Advance().kind;
            auto right = ParseUnary();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseUnary() {
        if (Peek().kind == TokKind::Amp && Peek(1).kind == TokKind::Var) {
            Advance(); // '&'
            Token vt = Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::VarAddr;
            n->name = vt.text;
            return n;
        }
        if (Peek().kind == TokKind::Minus || Peek().kind == TokKind::Plus ||
            Peek().kind == TokKind::Bang || Peek().kind == TokKind::Tilde) {
            TokKind op = Advance().kind;
            auto inner = ParseUnary();
            if (!inner) return nullptr;
            if (op == TokKind::Plus) return inner;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Unary;
            n->op = op;
            n->lhs = inner;
            return n;
        }
        return ParsePrimary();
    }

    std::shared_ptr<ExprNode> ParsePrimary() {
        const Token& t = Peek();
        if (t.kind == TokKind::Int || t.kind == TokKind::KwTrue || t.kind == TokKind::KwFalse) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Literal;
            n->lit = Value::MakeInt(t.iVal);
            return n;
        }
        if (t.kind == TokKind::Float) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Literal;
            n->lit = Value::MakeFloat(t.fVal);
            return n;
        }
        if (t.kind == TokKind::Str) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Literal;
            n->lit = Value::MakeStr(t.text);
            return n;
        }
        if (t.kind == TokKind::Var) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Var;
            n->name = t.text;
            return n;
        }
        if (t.kind == TokKind::Sym) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Sym;
            n->name = t.text;
            return n;
        }
        if (Match(TokKind::LParen)) {
            auto inner = ParseExpr();
            if (!inner) return nullptr;
            if (!Match(TokKind::RParen)) return MakeErr("expected ')'");
            return inner;
        }
        if (t.kind == TokKind::Ident) {
            std::string id = Advance().text;
            MemType mt = MemType::U32;
            if (ParseMemTypeName(id, mt) && Match(TokKind::LBracket)) {
                auto addr = ParseExpr();
                if (!addr) return nullptr;
                if (!Match(TokKind::RBracket)) return MakeErr("expected ']'");
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprNode::Kind::MemDeref;
                n->memType = mt;
                n->lhs = addr;
                return n;
            }
            if (Match(TokKind::LParen)) {
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprNode::Kind::BuiltinCall;
                n->name = id;
                if (Peek().kind != TokKind::RParen) {
                    while (true) {
                        auto arg = ParseExpr();
                        if (!arg) return nullptr;
                        n->args.push_back(arg);
                        if (!Match(TokKind::Comma)) break;
                    }
                }
                if (!Match(TokKind::RParen)) return MakeErr("expected ')' in call to " + id);
                return n;
            }
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Ident;
            n->name = id;
            return n;
        }
        if (t.kind == TokKind::KwReturn) {
            return MakeErr("unexpected 'return' in expression; bare 'return' is a script-exit statement (use return_val(x) to return a value from a hooked function)");
        }
        return MakeErr("unexpected token '" + t.text + "'");
    }
};

} // namespace

bool CompileExpression(const std::string& src, CompiledExpr& out, std::string& outError) {
    out = CompiledExpr{};
    std::string lexErr;
    auto toks = Tokenize(src, lexErr);
    if (!lexErr.empty()) { outError = lexErr; return false; }
    Parser p(std::move(toks));
    auto root = p.ParseExpr();
    if (!root) { outError = p.error; return false; }
    if (p.Peek().kind != TokKind::Eof) {
        outError = "unexpected trailing token '" + p.Peek().text + "'";
        return false;
    }
    out.root = root;
    return true;
}

bool CompileProgram(const std::string& src, Program& out, std::string& outError) {
    out = Program{};
    std::string lexErr;
    auto toks = Tokenize(src, lexErr);
    if (!lexErr.empty()) { outError = lexErr; return false; }
    Parser p(std::move(toks));
    if (!p.ParseProgramStmts(out.stmts, false)) {
        outError = p.error;
        return false;
    }
    return true;
}

// ============================================================================
// Runtime Register / Memory / Call Helpers
// ============================================================================
namespace {

struct PersistentBuf {
    uint8_t* ptr = nullptr;
    size_t cap = 0;
};

std::mutex g_bufMutex;
std::unordered_map<int64_t, PersistentBuf> g_namedBufs;
std::vector<uint8_t*> g_retiredOrAnonBufs;

} // namespace

uintptr_t GetOrAllocNamedBuf(int64_t id, size_t minSize) {
    constexpr size_t kMaxBufBytes = 16u * 1024u * 1024u;
    size_t req = std::clamp<size_t>(minSize, 1u, kMaxBufBytes);
    std::lock_guard<std::mutex> lock(g_bufMutex);
    auto it = g_namedBufs.find(id);
    if (it != g_namedBufs.end() && it->second.ptr && it->second.cap >= req) {
        return reinterpret_cast<uintptr_t>(it->second.ptr);
    }
    size_t newCap = std::max<size_t>(65536u, (req + 4095u) & ~size_t(4095u));
    uint8_t* newPtr = nullptr;
    if (newCap <= 65536u) {
        newPtr = mem::AllocDataNear(mem::GetExeBase(), newCap);
        if (newPtr) std::memset(newPtr, 0, newCap);
    }
    if (!newPtr) {
        newPtr = static_cast<uint8_t*>(VirtualAlloc(nullptr, newCap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    }
    if (!newPtr) return 0;
    if (it != g_namedBufs.end() && it->second.ptr) {
        std::memcpy(newPtr, it->second.ptr, it->second.cap);
        g_retiredOrAnonBufs.push_back(it->second.ptr);
    }
    g_namedBufs[id] = PersistentBuf{newPtr, newCap};
    return reinterpret_cast<uintptr_t>(newPtr);
}

namespace {

uintptr_t ResolveSpecialSymbolAddr(const std::string& symName, VarStore* vars) {
    if (symName.rfind("var:", 0) == 0 && vars) {
        return reinterpret_cast<uintptr_t>(vars->GetOrCreateSlot(symName.substr(4)));
    }
    if (symName.rfind("var_i64:", 0) == 0 && vars) {
        return reinterpret_cast<uintptr_t>(vars->GetOrCreateSlot(symName.substr(8))) + offsetof(VarLiveSlot, iVal);
    }
    if (symName.rfind("var_f32:", 0) == 0 && vars) {
        return reinterpret_cast<uintptr_t>(vars->GetOrCreateSlot(symName.substr(8))) + offsetof(VarLiveSlot, f32Bits);
    }
    if (symName.rfind("var_f64:", 0) == 0 && vars) {
        return reinterpret_cast<uintptr_t>(vars->GetOrCreateSlot(symName.substr(8))) + offsetof(VarLiveSlot, f64Bits);
    }
    if (symName.rfind("buf:", 0) == 0) {
        char* end = nullptr;
        int64_t id = _strtoi64(symName.c_str() + 4, &end, 0);
        if (end != symName.c_str() + 4 && *end == '\0') {
            return GetOrAllocNamedBuf(id, 65536u);
        }
    }
    return 0;
}

uintptr_t AllocAnonBuf(size_t sz) {
    constexpr size_t kMaxBufBytes = 16u * 1024u * 1024u;
    size_t allocSz = std::clamp<size_t>(sz, 64u, kMaxBufBytes);
    auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, allocSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!p) return 0;
    std::lock_guard<std::mutex> lock(g_bufMutex);
    g_retiredOrAnonBufs.push_back(p);
    return reinterpret_cast<uintptr_t>(p);
}

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool ParseHexBytes(const std::string& hexStr, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    outBytes.reserve(hexStr.size() / 2);
    size_t i = 0;
    while (i < hexStr.size()) {
        char c = hexStr[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ';') {
            ++i;
            continue;
        }
        if (c == '0' && i + 1 < hexStr.size() && (hexStr[i + 1] == 'x' || hexStr[i + 1] == 'X')) {
            i += 2;
            continue;
        }
        int hi = HexVal(c);
        if (hi < 0 || i + 1 >= hexStr.size()) return false;
        int lo = HexVal(hexStr[i + 1]);
        if (lo < 0) return false;
        outBytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
        i += 2;
    }
    return !outBytes.empty();
}

bool ReadMemTyped(uintptr_t addr, MemType mt, Value& out) {
    switch (mt) {
        case MemType::U8: { uint8_t v = 0; if (!mem::FastRead(addr, &v, 1)) return false; out = Value::MakeInt(v); return true; }
        case MemType::I8: { int8_t v = 0; if (!mem::FastRead(addr, &v, 1)) return false; out = Value::MakeInt(v); return true; }
        case MemType::U16: { uint16_t v = 0; if (!mem::FastRead(addr, &v, 2)) return false; out = Value::MakeInt(v); return true; }
        case MemType::I16: { int16_t v = 0; if (!mem::FastRead(addr, &v, 2)) return false; out = Value::MakeInt(v); return true; }
        case MemType::U32: { uint32_t v = 0; if (!mem::FastRead(addr, &v, 4)) return false; out = Value::MakeUInt(v); return true; }
        case MemType::I32: { int32_t v = 0; if (!mem::FastRead(addr, &v, 4)) return false; out = Value::MakeInt(v); return true; }
        case MemType::U64: { uint64_t v = 0; if (!mem::FastRead(addr, &v, 8)) return false; out = Value::MakeUInt(v); return true; }
        case MemType::I64: { int64_t v = 0; if (!mem::FastRead(addr, &v, 8)) return false; out = Value::MakeInt(v); return true; }
        case MemType::F32: { float v = 0; if (!mem::FastRead(addr, &v, 4)) return false; out = Value::MakeFloat(v); return true; }
        case MemType::F64: { double v = 0; if (!mem::FastRead(addr, &v, 8)) return false; out = Value::MakeDouble(v); return true; }
        case MemType::Ptr: { uintptr_t v = 0; if (!mem::FastRead(addr, &v, sizeof(v))) return false; out = Value::MakeUInt(v); return true; }
    }
    return false;
}

bool WriteMemTyped(uintptr_t addr, MemType mt, const Value& val) {
    switch (mt) {
        case MemType::U8: { uint8_t v = static_cast<uint8_t>(val.AsUInt()); return mem::FastWrite(addr, &v, 1); }
        case MemType::I8: { int8_t v = static_cast<int8_t>(val.AsInt()); return mem::FastWrite(addr, &v, 1); }
        case MemType::U16: { uint16_t v = static_cast<uint16_t>(val.AsUInt()); return mem::FastWrite(addr, &v, 2); }
        case MemType::I16: { int16_t v = static_cast<int16_t>(val.AsInt()); return mem::FastWrite(addr, &v, 2); }
        case MemType::U32: { uint32_t v = static_cast<uint32_t>(val.AsUInt()); return mem::FastWrite(addr, &v, 4); }
        case MemType::I32: { int32_t v = static_cast<int32_t>(val.AsInt()); return mem::FastWrite(addr, &v, 4); }
        case MemType::U64: { uint64_t v = val.AsUInt(); return mem::FastWrite(addr, &v, 8); }
        case MemType::I64: { int64_t v = val.AsInt(); return mem::FastWrite(addr, &v, 8); }
        case MemType::F32: { float v = static_cast<float>(val.AsFloat()); return mem::FastWrite(addr, &v, 4); }
        case MemType::F64: { double v = val.AsFloat(); return mem::FastWrite(addr, &v, 8); }
        case MemType::Ptr: { uintptr_t v = static_cast<uintptr_t>(val.AsUInt()); return mem::FastWrite(addr, &v, sizeof(v)); }
    }
    return false;
}

bool ReadRegById(RegId id, ExecEnv& env, Value& out) {
    if (id == RegId::None) return false;

    if (env.leave) {
        switch (id) {
            case RegId::Ret:
#ifdef TML_X64
                out = Value::MakeUInt(env.leave->rax);
#else
                out = Value::MakeUInt(env.leave->eax);
#endif
                return true;
            case RegId::Iret:
#ifdef TML_X64
                out = Value::MakeInt(static_cast<int32_t>(env.leave->rax));
#else
                out = Value::MakeInt(static_cast<int32_t>(env.leave->eax));
#endif
                return true;
            case RegId::Fret:
            case RegId::FpuRet: {
#ifdef TML_X64
                float fv = 0.0f;
                std::memcpy(&fv, env.leave->xmm0, 4);
                out = Value::MakeFloat(fv);
#else
                out = Value::MakeFloat(env.leave->fpuRet);
#endif
                return true;
            }
            case RegId::Dret: {
#ifdef TML_X64
                double dv = 0.0;
                std::memcpy(&dv, env.leave->xmm0, 8);
                out = Value::MakeDouble(dv);
#else
                out = Value::MakeDouble(env.leave->fpuRetD);
#endif
                return true;
            }
            case RegId::Rax:
            case RegId::Eax:
#ifdef TML_X64
                out = Value::MakeUInt(id == RegId::Eax ? static_cast<uint32_t>(env.leave->rax) : env.leave->rax);
#else
                out = Value::MakeUInt(env.leave->eax);
#endif
                return true;
            case RegId::Rdx:
            case RegId::Edx:
#ifdef TML_X64
                out = Value::MakeUInt(id == RegId::Edx ? static_cast<uint32_t>(env.leave->rdx) : env.leave->rdx);
#else
                out = Value::MakeUInt(env.leave->edx);
#endif
                return true;
            case RegId::Xmm0: {
                float fv = 0.0f;
                std::memcpy(&fv, env.leave->xmm0, 4);
                out = Value::MakeFloat(fv);
                return true;
            }
            default: break;
        }
    }

    if (env.savedArgs && id >= RegId::Arg1 && id <= RegId::Arg8) {
        int idx = static_cast<int>(id) - static_cast<int>(RegId::Arg1);
        if (idx < env.savedArgCount) {
            out = (*env.savedArgs)[idx];
            return true;
        }
    }

    if (env.cpu) {
        CpuContext* c = env.cpu;
#ifdef TML_X64
        switch (id) {
            case RegId::Rax: out = Value::MakeUInt(c->rax); return true;
            case RegId::Rbx: out = Value::MakeUInt(c->rbx); return true;
            case RegId::Rcx: case RegId::Arg1: out = Value::MakeUInt(c->rcx); return true;
            case RegId::Rdx: case RegId::Arg2: out = Value::MakeUInt(c->rdx); return true;
            case RegId::Rsi: out = Value::MakeUInt(c->rsi); return true;
            case RegId::Rdi: out = Value::MakeUInt(c->rdi); return true;
            case RegId::Rbp: out = Value::MakeUInt(c->rbp); return true;
            case RegId::Rsp: out = Value::MakeUInt(c->rsp); return true;
            case RegId::R8:  case RegId::Arg3: out = Value::MakeUInt(c->r8); return true;
            case RegId::R9:  case RegId::Arg4: out = Value::MakeUInt(c->r9); return true;
            case RegId::R10: out = Value::MakeUInt(c->r10); return true;
            case RegId::R11: out = Value::MakeUInt(c->r11); return true;
            case RegId::R12: out = Value::MakeUInt(c->r12); return true;
            case RegId::R13: out = Value::MakeUInt(c->r13); return true;
            case RegId::R14: out = Value::MakeUInt(c->r14); return true;
            case RegId::R15: out = Value::MakeUInt(c->r15); return true;
            case RegId::Eax: out = Value::MakeUInt(static_cast<uint32_t>(c->rax)); return true;
            case RegId::Ebx: out = Value::MakeUInt(static_cast<uint32_t>(c->rbx)); return true;
            case RegId::Ecx: out = Value::MakeUInt(static_cast<uint32_t>(c->rcx)); return true;
            case RegId::Edx: out = Value::MakeUInt(static_cast<uint32_t>(c->rdx)); return true;
            case RegId::Esi: out = Value::MakeUInt(static_cast<uint32_t>(c->rsi)); return true;
            case RegId::Edi: out = Value::MakeUInt(static_cast<uint32_t>(c->rdi)); return true;
            case RegId::Ebp: out = Value::MakeUInt(static_cast<uint32_t>(c->rbp)); return true;
            case RegId::Esp: out = Value::MakeUInt(static_cast<uint32_t>(c->rsp)); return true;
            case RegId::R8d: out = Value::MakeUInt(static_cast<uint32_t>(c->r8)); return true;
            case RegId::R9d: out = Value::MakeUInt(static_cast<uint32_t>(c->r9)); return true;
            case RegId::R10d: out = Value::MakeUInt(static_cast<uint32_t>(c->r10)); return true;
            case RegId::R11d: out = Value::MakeUInt(static_cast<uint32_t>(c->r11)); return true;
            case RegId::R12d: out = Value::MakeUInt(static_cast<uint32_t>(c->r12)); return true;
            case RegId::R13d: out = Value::MakeUInt(static_cast<uint32_t>(c->r13)); return true;
            case RegId::R14d: out = Value::MakeUInt(static_cast<uint32_t>(c->r14)); return true;
            case RegId::R15d: out = Value::MakeUInt(static_cast<uint32_t>(c->r15)); return true;
            case RegId::Arg5: case RegId::Arg6: case RegId::Arg7: case RegId::Arg8: {
                int slot = static_cast<int>(id) - static_cast<int>(RegId::Arg5);
                uint64_t v = 0;
                uintptr_t stackOff = 0x28 + static_cast<uintptr_t>(slot) * 8;
                mem::FastRead(static_cast<uintptr_t>(c->rsp) + stackOff, &v, 8);
                out = Value::MakeUInt(v);
                return true;
            }
            case RegId::Farg1: case RegId::Farg2: case RegId::Farg3: case RegId::Farg4: {
                int idx = static_cast<int>(id) - static_cast<int>(RegId::Farg1);
                float fv = 0.0f;
                std::memcpy(&fv, c->xmm[idx], 4);
                out = Value::MakeFloat(fv);
                return true;
            }
            case RegId::Caller: {
                uint64_t ret = 0;
                mem::FastRead(static_cast<uintptr_t>(c->rsp), &ret, 8);
                out = Value::MakeUInt(ret);
                return true;
            }
            default:
                if (id >= RegId::Xmm0 && id <= RegId::Xmm15) {
                    int idx = static_cast<int>(id) - static_cast<int>(RegId::Xmm0);
                    float fv = 0.0f;
                    std::memcpy(&fv, c->xmm[idx], 4);
                    out = Value::MakeFloat(fv);
                    return true;
                }
                break;
        }
#else
        switch (id) {
            case RegId::Eax: out = Value::MakeUInt(c->eax); return true;
            case RegId::Ebx: out = Value::MakeUInt(c->ebx); return true;
            case RegId::Ecx: out = Value::MakeUInt(c->ecx); return true;
            case RegId::Edx: out = Value::MakeUInt(c->edx); return true;
            case RegId::Esi: out = Value::MakeUInt(c->esi); return true;
            case RegId::Edi: out = Value::MakeUInt(c->edi); return true;
            case RegId::Ebp: out = Value::MakeUInt(c->ebp); return true;
            case RegId::Esp: out = Value::MakeUInt(c->esp); return true;
            case RegId::Arg1: case RegId::Arg2: case RegId::Arg3: case RegId::Arg4:
            case RegId::Arg5: case RegId::Arg6: case RegId::Arg7: case RegId::Arg8: {
                int k = static_cast<int>(id) - static_cast<int>(RegId::Arg1);
                if (env.abi == CallAbi::Thiscall) {
                    if (k == 0) { out = Value::MakeUInt(c->ecx); return true; }
                    --k;
                } else if (env.abi == CallAbi::Fastcall) {
                    if (k == 0) { out = Value::MakeUInt(c->ecx); return true; }
                    if (k == 1) { out = Value::MakeUInt(c->edx); return true; }
                    k -= 2;
                }
                uint32_t v = 0;
                uintptr_t baseOff = 4 + static_cast<uintptr_t>(k) * 4;
                mem::FastRead(static_cast<uintptr_t>(c->esp) + baseOff, &v, 4);
                out = Value::MakeUInt(v);
                return true;
            }
            case RegId::Farg1: case RegId::Farg2: case RegId::Farg3: case RegId::Farg4:
            case RegId::Farg5: case RegId::Farg6: case RegId::Farg7: case RegId::Farg8: {
                int k = static_cast<int>(id) - static_cast<int>(RegId::Farg1);
                uintptr_t baseOff = 4 + static_cast<uintptr_t>(k) * 4;
                float fv = 0.0f;
                mem::FastRead(static_cast<uintptr_t>(c->esp) + baseOff, &fv, 4);
                out = Value::MakeFloat(fv);
                return true;
            }
            case RegId::Caller: {
                uint32_t ret = 0;
                mem::FastRead(static_cast<uintptr_t>(c->esp), &ret, 4);
                out = Value::MakeUInt(ret);
                return true;
            }
            default:
                if (id >= RegId::Xmm0 && id <= RegId::Xmm7) {
                    int idx = static_cast<int>(id) - static_cast<int>(RegId::Xmm0);
                    float fv = 0.0f;
                    std::memcpy(&fv, c->xmm[idx], 4);
                    out = Value::MakeFloat(fv);
                    return true;
                }
                break;
        }
#endif
    }

    if (id == RegId::Exe) {
        out = Value::MakeUInt(env.symbols && env.symbols->exeBase ? env.symbols->exeBase : mem::GetExeBase());
        return true;
    }

    return false;
}

bool WriteRegById(RegId id, ExecEnv& env, const Value& val) {
    if (id == RegId::None) return false;

    if (env.leave) {
        switch (id) {
            case RegId::Ret:
            case RegId::Rax:
            case RegId::Eax:
#ifdef TML_X64
                env.leave->rax = (id == RegId::Eax) ? static_cast<uint32_t>(val.AsUInt()) : val.AsUInt();
#else
                env.leave->eax = static_cast<uint32_t>(val.AsUInt());
#endif
                return true;
            case RegId::Rdx:
            case RegId::Edx:
#ifdef TML_X64
                env.leave->rdx = (id == RegId::Edx) ? static_cast<uint32_t>(val.AsUInt()) : val.AsUInt();
#else
                env.leave->edx = static_cast<uint32_t>(val.AsUInt());
#endif
                return true;
            case RegId::Fret:
            case RegId::Xmm0:
            case RegId::FpuRet: {
                float fv = static_cast<float>(val.AsFloat());
#ifdef TML_X64
                std::memcpy(env.leave->xmm0, &fv, 4);
#else
                if (id == RegId::Xmm0) {
                    std::memcpy(env.leave->xmm0, &fv, 4);
                } else {
                    env.leave->hasFpuRet = 1;
                    env.leave->fpuRet = fv;
                }
#endif
                return true;
            }
            case RegId::Dret: {
                double dv = val.AsFloat();
#ifdef TML_X64
                std::memcpy(env.leave->xmm0, &dv, 8);
#else
                env.leave->hasFpuRet = 2;
                env.leave->fpuRetD = dv;
#endif
                return true;
            }
            default: break;
        }
    }

    if (env.cpu) {
        CpuContext* c = env.cpu;
#ifdef TML_X64
        switch (id) {
            case RegId::Rax: c->rax = val.AsUInt(); return true;
            case RegId::Rbx: c->rbx = val.AsUInt(); return true;
            case RegId::Rcx: case RegId::Arg1: c->rcx = val.AsUInt(); return true;
            case RegId::Rdx: case RegId::Arg2: c->rdx = val.AsUInt(); return true;
            case RegId::Rsi: c->rsi = val.AsUInt(); return true;
            case RegId::Rdi: c->rdi = val.AsUInt(); return true;
            case RegId::Rbp: c->rbp = val.AsUInt(); return true;
            case RegId::Rsp: c->rsp = val.AsUInt(); return true;
            case RegId::R8:  case RegId::Arg3: c->r8 = val.AsUInt(); return true;
            case RegId::R9:  case RegId::Arg4: c->r9 = val.AsUInt(); return true;
            case RegId::R10: c->r10 = val.AsUInt(); return true;
            case RegId::R11: c->r11 = val.AsUInt(); return true;
            case RegId::R12: c->r12 = val.AsUInt(); return true;
            case RegId::R13: c->r13 = val.AsUInt(); return true;
            case RegId::R14: c->r14 = val.AsUInt(); return true;
            case RegId::R15: c->r15 = val.AsUInt(); return true;
            case RegId::Eax: c->rax = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Ebx: c->rbx = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Ecx: c->rcx = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Edx: c->rdx = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Esi: c->rsi = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Edi: c->rdi = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Ebp: c->rbp = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Esp: c->rsp = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R8d: c->r8 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R9d: c->r9 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R10d: c->r10 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R11d: c->r11 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R12d: c->r12 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R13d: c->r13 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R14d: c->r14 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::R15d: c->r15 = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Farg1: case RegId::Farg2: case RegId::Farg3: case RegId::Farg4: {
                int idx = static_cast<int>(id) - static_cast<int>(RegId::Farg1);
                float fv = static_cast<float>(val.AsFloat());
                std::memcpy(c->xmm[idx], &fv, 4);
                return true;
            }
            default:
                if (id >= RegId::Xmm0 && id <= RegId::Xmm15) {
                    int idx = static_cast<int>(id) - static_cast<int>(RegId::Xmm0);
                    float fv = static_cast<float>(val.AsFloat());
                    std::memcpy(c->xmm[idx], &fv, 4);
                    return true;
                }
                break;
        }
#else
        switch (id) {
            case RegId::Eax: c->eax = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Ebx: c->ebx = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Ecx: c->ecx = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Edx: c->edx = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Esi: c->esi = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Edi: c->edi = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Ebp: c->ebp = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Esp: c->esp = static_cast<uint32_t>(val.AsUInt()); return true;
            case RegId::Arg1: case RegId::Arg2: case RegId::Arg3: case RegId::Arg4:
            case RegId::Arg5: case RegId::Arg6: case RegId::Arg7: case RegId::Arg8: {
                int k = static_cast<int>(id) - static_cast<int>(RegId::Arg1);
                if (env.abi == CallAbi::Thiscall) {
                    if (k == 0) { c->ecx = static_cast<uint32_t>(val.AsUInt()); return true; }
                    --k;
                } else if (env.abi == CallAbi::Fastcall) {
                    if (k == 0) { c->ecx = static_cast<uint32_t>(val.AsUInt()); return true; }
                    if (k == 1) { c->edx = static_cast<uint32_t>(val.AsUInt()); return true; }
                    k -= 2;
                }
                uint32_t v = static_cast<uint32_t>(val.AsUInt());
                uintptr_t baseOff = 4 + static_cast<uintptr_t>(k) * 4;
                return mem::FastWrite(static_cast<uintptr_t>(c->esp) + baseOff, &v, 4);
            }
            case RegId::Farg1: case RegId::Farg2: case RegId::Farg3: case RegId::Farg4:
            case RegId::Farg5: case RegId::Farg6: case RegId::Farg7: case RegId::Farg8: {
                int k = static_cast<int>(id) - static_cast<int>(RegId::Farg1);
                float fv = static_cast<float>(val.AsFloat());
                uintptr_t baseOff = 4 + static_cast<uintptr_t>(k) * 4;
                return mem::FastWrite(static_cast<uintptr_t>(c->esp) + baseOff, &fv, 4);
            }
            default:
                if (id >= RegId::Xmm0 && id <= RegId::Xmm7) {
                    int idx = static_cast<int>(id) - static_cast<int>(RegId::Xmm0);
                    float fv = static_cast<float>(val.AsFloat());
                    std::memcpy(c->xmm[idx], &fv, 4);
                    return true;
                }
                break;
        }
#endif
    }
    return false;
}

bool ReadRegOrArg(const std::string& name, ExecEnv& env, Value& out) {
    return ReadRegById(ParseRegId(name), env, out);
}

bool WriteRegOrArg(const std::string& name, ExecEnv& env, const Value& val) {
    return WriteRegById(ParseRegId(name), env, val);
}

enum class CallRetKind : uint8_t { Int, Float32, Float64 };

#ifndef TML_X64
template <typename RetT>
RetT InvokeX86Slots(uintptr_t fnAddr, CallAbi abi, const uint32_t* b, size_t nSlots) {
    if (abi == CallAbi::Stdcall) {
        switch (nSlots) {
            case 0: return reinterpret_cast<RetT(__stdcall*)()>(fnAddr)();
            case 1: return reinterpret_cast<RetT(__stdcall*)(uint32_t)>(fnAddr)(b[0]);
            case 2: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]);
            case 3: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]);
            case 4: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]);
            case 5: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4]);
            case 6: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5]);
            case 7: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
            default: return reinterpret_cast<RetT(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
    }
    if (abi == CallAbi::Thiscall) {
        switch (nSlots) {
            case 0:
            case 1: return reinterpret_cast<RetT(__thiscall*)(uint32_t)>(fnAddr)(b[0]);
            case 2: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]);
            case 3: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]);
            case 4: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]);
            case 5: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4]);
            case 6: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5]);
            case 7: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
            default: return reinterpret_cast<RetT(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
    }
    if (abi == CallAbi::Fastcall) {
        switch (nSlots) {
            case 0:
            case 1:
            case 2: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]);
            case 3: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]);
            case 4: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]);
            case 5: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4]);
            case 6: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5]);
            case 7: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
            default: return reinterpret_cast<RetT(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
    }
    using FnC = RetT(__cdecl*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    return reinterpret_cast<FnC>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
}
#endif

Value InvokeGameFunction(const std::vector<Value>& args, CallRetKind retKind, ExecEnv& env) {
    if (args.empty()) return Value::MakeInt(0);
    uintptr_t fnAddr = static_cast<uintptr_t>(args[0].AsUInt());
    if (fnAddr == 0) return Value::MakeInt(0);

    size_t idx = 1;
    CallAbi abi = env.abi;
    if (idx < args.size() && args[idx].kind == Value::Kind::Str) {
        std::string a = ToLowerAscii(args[idx].s);
        if (a == "cdecl") { abi = CallAbi::Cdecl; ++idx; }
        else if (a == "stdcall") { abi = CallAbi::Stdcall; ++idx; }
        else if (a == "thiscall") { abi = CallAbi::Thiscall; ++idx; }
        else if (a == "fastcall") { abi = CallAbi::Fastcall; ++idx; }
        else if (a == "auto") { abi = CallAbi::Auto; ++idx; }
    }

#ifdef TML_X64
    (void)abi;
    uint64_t gpArgs[8] = {};
    uint64_t xmmArgs[4] = {};
    size_t nArgs = 0;
    for (; idx < args.size() && nArgs < 8; ++idx, ++nArgs) {
        uint64_t val64 = 0;
        if (args[idx].kind == Value::Kind::Str) {
            val64 = reinterpret_cast<uintptr_t>(args[idx].s.c_str());
        } else if (args[idx].kind == Value::Kind::Float) {
            if (args[idx].isDouble) {
                std::memcpy(&val64, &args[idx].f, 8);
            } else {
                float fv = static_cast<float>(args[idx].f);
                uint32_t bits = 0;
                std::memcpy(&bits, &fv, 4);
                val64 = bits;
            }
        } else {
            val64 = args[idx].AsUInt();
        }
        gpArgs[nArgs] = val64;
        if (nArgs < 4) {
            xmmArgs[nArgs] = val64;
        }
    }

    uint64_t outRax = 0;
    uint64_t outXmm0 = 0;
    TML_InvokeX64(fnAddr, gpArgs, xmmArgs, &outRax, &outXmm0);

    if (retKind == CallRetKind::Float32) {
        uint32_t bits = static_cast<uint32_t>(outXmm0);
        float fv = 0.0f;
        std::memcpy(&fv, &bits, 4);
        return Value::MakeFloat(fv);
    }
    if (retKind == CallRetKind::Float64) {
        double dv = 0.0;
        std::memcpy(&dv, &outXmm0, 8);
        return Value::MakeDouble(dv);
    }
    return Value::MakeUInt(outRax);
#else
    uint32_t b[16] = {};
    size_t nSlots = 0;
    for (; idx < args.size() && nSlots < 8; ++idx) {
        if (args[idx].kind == Value::Kind::Str) {
            b[nSlots++] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[idx].s.c_str()));
        } else if (args[idx].kind == Value::Kind::Float) {
            if (args[idx].isDouble) {
                if (nSlots + 2 > 8) break;
                uint64_t bits = 0;
                std::memcpy(&bits, &args[idx].f, 8);
                b[nSlots++] = static_cast<uint32_t>(bits & 0xFFFFFFFFu);
                b[nSlots++] = static_cast<uint32_t>(bits >> 32);
            } else {
                float fv = static_cast<float>(args[idx].f);
                uint32_t bits = 0;
                std::memcpy(&bits, &fv, 4);
                b[nSlots++] = bits;
            }
        } else {
            b[nSlots++] = static_cast<uint32_t>(args[idx].AsUInt());
        }
    }

    if (retKind == CallRetKind::Float32) {
        return Value::MakeFloat(InvokeX86Slots<float>(fnAddr, abi, b, nSlots));
    }
    if (retKind == CallRetKind::Float64) {
        return Value::MakeDouble(InvokeX86Slots<double>(fnAddr, abi, b, nSlots));
    }
    return Value::MakeUInt(InvokeX86Slots<uint32_t>(fnAddr, abi, b, nSlots));
#endif
}

bool ReadLocal(const ExecEnv& env, int32_t slot, const std::string& name, Value& out) {
    if (slot >= 0 && static_cast<uint32_t>(slot) < env.fastLocalCount && env.fastLocals) {
        out = env.fastLocals[slot];
        return true;
    }
    if (env.fastLocals && env.fastLocalNames) {
        size_t limit = std::min(env.fastLocalNames->size(), static_cast<size_t>(env.fastLocalCount));
        for (size_t i = 0; i < limit; ++i) {
            if ((*env.fastLocalNames)[i] == name) {
                out = env.fastLocals[i];
                return true;
            }
        }
    }
    if (env.dynamicLocals) {
        auto it = env.dynamicLocals->find(name);
        if (it != env.dynamicLocals->end()) {
            out = it->second;
            return true;
        }
    }
    return false;
}

std::string FormatTemplateValue(const Value& v, const std::string& rawFmt) {
    std::string fmt = Trim(rawFmt);
    std::string lowFmt = ToLowerAscii(fmt);
    char buf[64];
    if (fmt == "x") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%llx", static_cast<unsigned long long>(v.AsUInt()));
        return buf;
    }
    if (fmt == "X") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%llX", static_cast<unsigned long long>(v.AsUInt()));
        return buf;
    }
    if (fmt == "#x") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%llx", static_cast<unsigned long long>(v.AsUInt()));
        return buf;
    }
    if (fmt == "#X") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%llX", static_cast<unsigned long long>(v.AsUInt()));
        return buf;
    }
    if (lowFmt == "hex") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%llX", static_cast<unsigned long long>(v.AsUInt()));
        return buf;
    }
    if (lowFmt == "#hex") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%llX", static_cast<unsigned long long>(v.AsUInt()));
        return buf;
    }
    if (lowFmt == "f" || lowFmt == "float") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.4f", v.AsFloat());
        return buf;
    }
    if (lowFmt == "d" || lowFmt == "i") {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%lld", static_cast<long long>(v.AsInt()));
        return buf;
    }
    return v.AsString();
}

void WriteLocal(ExecEnv& env, int32_t slot, const std::string& name, const Value& v) {
    if (slot >= 0 && static_cast<uint32_t>(slot) < env.fastLocalCount && env.fastLocals) {
        env.fastLocals[slot] = v;
        return;
    }
    if (!env.dynamicLocals) {
        env.dynamicLocals = new std::unordered_map<std::string, Value>();
    }
    (*env.dynamicLocals)[name] = v;
}

Value EvalNode(const ExprNode* n, ExecEnv& env) {
    if (!n) return Value::MakeInt(0);
    switch (n->kind) {
        case ExprNode::Kind::Literal:
            return n->lit;

        case ExprNode::Kind::Var: {
            Value v;
            if (n->varSlot && ReadSlotFast(n->varSlot, v)) return v;
            if (env.vars && env.vars->Get(n->name, v)) return v;
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::VarAddr: {
            if (n->varSlot) {
                return Value::MakeUInt(reinterpret_cast<uintptr_t>(n->varSlot));
            }
            if (env.vars) {
                return Value::MakeUInt(reinterpret_cast<uintptr_t>(env.vars->GetOrCreateSlot(n->name)));
            }
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::Sym: {
            if (n->hasResolvedSym) {
                return Value::MakeUInt(n->resolvedSymAddr);
            }
            if (env.symbols) {
                auto it = env.symbols->symbols.find(n->name);
                if (it != env.symbols->symbols.end()) {
                    return Value::MakeUInt(it->second);
                }
            }
            uintptr_t special = ResolveSpecialSymbolAddr(n->name, env.vars);
            return Value::MakeUInt(special);
        }

        case ExprNode::Kind::Ident: {
            Value v;
            RegId rid = (n->regId != RegId::None) ? n->regId : ParseRegId(n->name);
            if (rid != RegId::None && ReadRegById(rid, env, v)) return v;
            if (ReadLocal(env, n->localSlot, n->name, v)) return v;
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::MemDeref: {
            uintptr_t addr = static_cast<uintptr_t>(EvalNode(n->lhs.get(), env).AsUInt());
            Value out;
            if (ReadMemTyped(addr, n->memType, out)) return out;
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::Unary: {
            Value v = EvalNode(n->lhs.get(), env);
            if (n->op == TokKind::Minus) {
                if (v.kind == Value::Kind::Float) {
                    return v.isDouble ? Value::MakeDouble(-v.f) : Value::MakeFloat(-v.f);
                }
                return Value::MakeInt(-v.AsInt());
            }
            if (n->op == TokKind::Bang) {
                return Value::MakeInt(v.AsBool() ? 0 : 1);
            }
            if (n->op == TokKind::Tilde) {
                return Value::MakeUInt(~v.AsUInt());
            }
            return v;
        }

        case ExprNode::Kind::Binary: {
            if (n->op == TokKind::AndAnd) {
                return Value::MakeInt((EvalNode(n->lhs.get(), env).AsBool() && EvalNode(n->rhs.get(), env).AsBool()) ? 1 : 0);
            }
            if (n->op == TokKind::OrOr) {
                return Value::MakeInt((EvalNode(n->lhs.get(), env).AsBool() || EvalNode(n->rhs.get(), env).AsBool()) ? 1 : 0);
            }
            Value a = EvalNode(n->lhs.get(), env);
            Value b = EvalNode(n->rhs.get(), env);
            if (a.kind == Value::Kind::Str || b.kind == Value::Kind::Str) {
                if (n->op == TokKind::Plus) return Value::MakeStr(a.AsString() + b.AsString());
                if (n->op == TokKind::Eq) return Value::MakeInt(a.AsString() == b.AsString() ? 1 : 0);
                if (n->op == TokKind::Ne) return Value::MakeInt(a.AsString() != b.AsString() ? 1 : 0);
            }
            bool useFloat = (a.kind == Value::Kind::Float || b.kind == Value::Kind::Float);
            if (useFloat) {
                double da = a.AsFloat();
                double db = b.AsFloat();
                bool isD = a.isDouble || b.isDouble;
                auto makeF = [isD](double v) { return isD ? Value::MakeDouble(v) : Value::MakeFloat(v); };
                switch (n->op) {
                    case TokKind::Plus: return makeF(da + db);
                    case TokKind::Minus: return makeF(da - db);
                    case TokKind::Star: return makeF(da * db);
                    case TokKind::Slash: return makeF(db != 0.0 ? (da / db) : 0.0);
                    case TokKind::Eq: return Value::MakeInt(da == db ? 1 : 0);
                    case TokKind::Ne: return Value::MakeInt(da != db ? 1 : 0);
                    case TokKind::Lt: return Value::MakeInt(da < db ? 1 : 0);
                    case TokKind::Le: return Value::MakeInt(da <= db ? 1 : 0);
                    case TokKind::Gt: return Value::MakeInt(da > db ? 1 : 0);
                    case TokKind::Ge: return Value::MakeInt(da >= db ? 1 : 0);
                    default: break;
                }
            }
            int64_t ia = a.AsInt();
            int64_t ib = b.AsInt();
            switch (n->op) {
                case TokKind::Plus: return Value::MakeInt(ia + ib);
                case TokKind::Minus: return Value::MakeInt(ia - ib);
                case TokKind::Star: return Value::MakeInt(ia * ib);
                case TokKind::Slash: return Value::MakeInt(ib != 0 ? (ia / ib) : 0);
                case TokKind::Percent: return Value::MakeInt(ib != 0 ? (ia % ib) : 0);
                case TokKind::Amp: return Value::MakeInt(ia & ib);
                case TokKind::Pipe: return Value::MakeInt(ia | ib);
                case TokKind::Caret: return Value::MakeInt(ia ^ ib);
                case TokKind::Shl: return Value::MakeInt(ia << (ib & 63));
                case TokKind::Shr: return Value::MakeUInt(static_cast<uint64_t>(ia) >> (ib & 63));
                case TokKind::Eq: return Value::MakeInt(ia == ib ? 1 : 0);
                case TokKind::Ne: return Value::MakeInt(ia != ib ? 1 : 0);
                case TokKind::Lt: return Value::MakeInt(ia < ib ? 1 : 0);
                case TokKind::Le: return Value::MakeInt(ia <= ib ? 1 : 0);
                case TokKind::Gt: return Value::MakeInt(ia > ib ? 1 : 0);
                case TokKind::Ge: return Value::MakeInt(ia >= ib ? 1 : 0);
                default: return Value::MakeInt(0);
            }
        }

        case ExprNode::Kind::BuiltinCall: {
            BuiltinId bid = (n->builtinId != BuiltinId::Unknown) ? n->builtinId : ParseBuiltinId(n->name);
            if (bid == BuiltinId::Select && n->args.size() >= 2) {
                bool cond = EvalNode(n->args[0].get(), env).AsBool();
                if (cond) return EvalNode(n->args[1].get(), env);
                return (n->args.size() >= 3) ? EvalNode(n->args[2].get(), env) : Value::MakeInt(0);
            }
            if (bid == BuiltinId::Pick && n->args.size() >= 2) {
                int64_t idx = EvalNode(n->args[0].get(), env).AsInt();
                size_t count = n->args.size() - 1;
                size_t clamped = (idx <= 0) ? 0 : (static_cast<size_t>(idx) >= count ? count - 1 : static_cast<size_t>(idx));
                return EvalNode(n->args[1 + clamped].get(), env);
            }
            if (bid == BuiltinId::SkipOriginal) {
                if (env.isCallSite) {
                    logger::LogError("skip_original() is invalid inside a call_site=true [Hook]; use return_val(0) instead");
                    return Value::MakeInt(0);
                }
                env.skippedOriginal = true;
                return Value::MakeInt(1);
            }
            if (bid == BuiltinId::ReloadMods) {
                mod_manager::RequestReload();
                return Value::MakeInt(1);
            }
            if (bid == BuiltinId::ToggleGui) {
                return Value::MakeInt(gui::ToggleMenu() ? 1 : 0);
            }

            // Evaluate arguments on stack for <= 10 args, heap fallback only if > 10
            Value smallArgs[10];
            std::vector<Value> bigArgs;
            Value* argv = smallArgs;
            const size_t argc = n->args.size();
            if (argc > 10) {
                bigArgs.resize(argc);
                argv = bigArgs.data();
            }
            for (size_t i = 0; i < argc; ++i) {
                argv[i] = EvalNode(n->args[i].get(), env);
            }

            switch (bid) {
                case BuiltinId::Va:
                    if (argc >= 1) {
                        uintptr_t cb = env.symbols ? env.symbols->canonicalImageBase : 0;
                        return Value::MakeUInt(mem::RebaseVa(static_cast<uintptr_t>(argv[0].AsUInt()), cb));
                    }
                    break;
                case BuiltinId::Min:
                    if (argc >= 2) {
                        if (argv[0].kind == Value::Kind::Float || argv[1].kind == Value::Kind::Float) {
                            double r = std::min(argv[0].AsFloat(), argv[1].AsFloat());
                            return (argv[0].isDouble || argv[1].isDouble) ? Value::MakeDouble(r) : Value::MakeFloat(r);
                        }
                        return Value::MakeInt(std::min(argv[0].AsInt(), argv[1].AsInt()));
                    }
                    break;
                case BuiltinId::Max:
                    if (argc >= 2) {
                        if (argv[0].kind == Value::Kind::Float || argv[1].kind == Value::Kind::Float) {
                            double r = std::max(argv[0].AsFloat(), argv[1].AsFloat());
                            return (argv[0].isDouble || argv[1].isDouble) ? Value::MakeDouble(r) : Value::MakeFloat(r);
                        }
                        return Value::MakeInt(std::max(argv[0].AsInt(), argv[1].AsInt()));
                    }
                    break;
                case BuiltinId::Clamp:
                    if (argc >= 3) {
                        if (argv[0].kind == Value::Kind::Float || argv[1].kind == Value::Kind::Float || argv[2].kind == Value::Kind::Float) {
                            double r = std::clamp(argv[0].AsFloat(), argv[1].AsFloat(), argv[2].AsFloat());
                            return (argv[0].isDouble || argv[1].isDouble || argv[2].isDouble) ? Value::MakeDouble(r) : Value::MakeFloat(r);
                        }
                        return Value::MakeInt(std::clamp(argv[0].AsInt(), argv[1].AsInt(), argv[2].AsInt()));
                    }
                    break;
                case BuiltinId::Abs:
                    if (argc >= 1) {
                        if (argv[0].kind == Value::Kind::Float) {
                            double r = std::fabs(argv[0].f);
                            return argv[0].isDouble ? Value::MakeDouble(r) : Value::MakeFloat(r);
                        }
                        return Value::MakeInt(std::llabs(argv[0].AsInt()));
                    }
                    break;
                case BuiltinId::Round:
                    if (argc >= 1) return Value::MakeInt(static_cast<int64_t>(std::llround(argv[0].AsFloat())));
                    break;
                case BuiltinId::Floor:
                    if (argc >= 1) {
                        double r = std::floor(argv[0].AsFloat());
                        return argv[0].isDouble ? Value::MakeDouble(r) : Value::MakeFloat(r);
                    }
                    break;
                case BuiltinId::Ceil:
                    if (argc >= 1) {
                        double r = std::ceil(argv[0].AsFloat());
                        return argv[0].isDouble ? Value::MakeDouble(r) : Value::MakeFloat(r);
                    }
                    break;
                case BuiltinId::Int:
                    if (argc >= 1) return Value::MakeInt(argv[0].AsInt());
                    break;
                case BuiltinId::UInt:
                    if (argc >= 1) return Value::MakeUInt(argv[0].AsUInt());
                    break;
                case BuiltinId::Float:
                    if (argc >= 1) return Value::MakeFloat(argv[0].AsFloat());
                    break;
                case BuiltinId::Double:
                    if (argc >= 1) return Value::MakeDouble(argv[0].AsFloat());
                    break;
                case BuiltinId::IsReadable:
                    if (argc >= 1) {
                        size_t len = (argc >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 4;
                        return Value::MakeInt(mem::IsReadable(static_cast<uintptr_t>(argv[0].AsUInt()), len) ? 1 : 0);
                    }
                    break;
                case BuiltinId::Str:
                    if (argc >= 1) {
                        uintptr_t p = static_cast<uintptr_t>(argv[0].AsUInt());
                        size_t maxLen = (argc >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 128;
                        std::string out;
                        for (size_t k = 0; k < maxLen; ++k) {
                            char ch = 0;
                            if (!mem::FastRead(p + k, &ch, 1) || ch == '\0') break;
                            out.push_back(ch);
                        }
                        return Value::MakeStr(out);
                    }
                    break;
                case BuiltinId::WStr:
                    if (argc >= 1) {
                        uintptr_t p = static_cast<uintptr_t>(argv[0].AsUInt());
                        size_t maxLen = (argc >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 128;
                        std::wstring w;
                        for (size_t k = 0; k < maxLen; ++k) {
                            wchar_t ch = 0;
                            if (!mem::FastRead(p + k * 2, &ch, 2) || ch == L'\0') break;
                            w.push_back(ch);
                        }
                        return Value::MakeStr(WideToUtf8(w));
                    }
                    break;
                case BuiltinId::StrEq:
                    if (argc >= 2) return Value::MakeInt(argv[0].AsString() == argv[1].AsString() ? 1 : 0);
                    break;
                case BuiltinId::StrIContains:
                    if (argc >= 2) {
                        std::string hay = ToLowerAscii(argv[0].AsString());
                        std::string ndl = ToLowerAscii(argv[1].AsString());
                        return Value::MakeInt(hay.find(ndl) != std::string::npos ? 1 : 0);
                    }
                    break;
                case BuiltinId::StrIEq:
                    if (argc >= 2) return Value::MakeInt(EqualsIgnoreCase(Trim(argv[0].AsString()), Trim(argv[1].AsString())) ? 1 : 0);
                    break;
                case BuiltinId::StrLen:
                    if (argc >= 1) return Value::MakeInt(static_cast<int64_t>(argv[0].AsString().size()));
                    break;
                case BuiltinId::StrConcat: {
                    std::string out;
                    for (size_t i = 0; i < argc; ++i) {
                        out += argv[i].AsString();
                    }
                    return Value::MakeStr(std::move(out));
                }
                case BuiltinId::StrFmt:
                    if (argc >= 1) {
                        if (n->compiledLogTmpl) {
                            std::string out;
                            out.reserve(64);
                            for (const auto& seg : n->compiledLogTmpl->segments) {
                                if (!seg.isExpr) {
                                    out += seg.text;
                                } else {
                                    Value v;
                                    bool resolved = false;
                                    if (seg.argIdx >= 0 && static_cast<size_t>(seg.argIdx) + 1 < argc) {
                                        v = argv[static_cast<size_t>(seg.argIdx) + 1];
                                        resolved = true;
                                    } else if (!seg.expr.empty()) {
                                        v = EvalNode(seg.expr.root.get(), env);
                                        resolved = true;
                                    }
                                    if (resolved) {
                                        out += FormatTemplateValue(v, seg.text);
                                    }
                                }
                            }
                            return Value::MakeStr(std::move(out));
                        } else {
                            std::string tmpl = argv[0].AsString();
                            std::vector<Value> rest(argv + 1, argv + argc);
                            return Value::MakeStr(FormatInterpolated(tmpl, env, &rest));
                        }
                    }
                    return Value::MakeStr("");
                case BuiltinId::FileExists:
                    if (argc >= 1) {
                        return Value::MakeInt(fsutil::FileExists(argv[0].AsString()) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::DirCount:
                    if (argc >= 1) {
                        std::string ext = (argc >= 2) ? argv[1].AsString() : "";
                        return Value::MakeInt(static_cast<int64_t>(fsutil::CountMatchingFiles(argv[0].AsString(), ext)));
                    }
                    return Value::MakeInt(0);
                case BuiltinId::DirEntry:
                    if (argc >= 3) {
                        return Value::MakeStr(fsutil::GetMatchingFileAt(argv[0].AsString(), argv[1].AsString(), argv[2].AsInt()));
                    } else if (argc == 2) {
                        return Value::MakeStr(fsutil::GetMatchingFileAt(argv[0].AsString(), "", argv[1].AsInt()));
                    }
                    return Value::MakeStr("");
                case BuiltinId::AudioPlay:
                    if (argc >= 2) {
                        int ch = static_cast<int>(argv[0].AsInt());
                        std::string path = argv[1].AsString();
                        bool loop = (argc >= 3) ? argv[2].AsBool() : false;
                        double fadeMs = (argc >= 4) ? argv[3].AsFloat() : 0.0;
                        double vol = (argc >= 5) ? argv[4].AsFloat() : 1.0;
                        double loopStartMs = (argc >= 6) ? argv[5].AsFloat() : -1.0;
                        double loopEndMs = (argc >= 7) ? argv[6].AsFloat() : -1.0;
                        return Value::MakeInt(audio::Play(ch, path, loop, fadeMs, vol, loopStartMs, loopEndMs) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::AudioStop:
                    if (argc >= 1) {
                        int ch = static_cast<int>(argv[0].AsInt());
                        double fadeMs = (argc >= 2) ? argv[1].AsFloat() : 0.0;
                        return Value::MakeInt(audio::Stop(ch, fadeMs) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::AudioPause:
                    if (argc >= 1) {
                        int ch = static_cast<int>(argv[0].AsInt());
                        double fadeMs = (argc >= 2) ? argv[1].AsFloat() : 0.0;
                        return Value::MakeInt(audio::Pause(ch, fadeMs) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::AudioResume:
                    if (argc >= 1) {
                        int ch = static_cast<int>(argv[0].AsInt());
                        double fadeMs = (argc >= 2) ? argv[1].AsFloat() : 0.0;
                        return Value::MakeInt(audio::Resume(ch, fadeMs) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::AudioSetVolume:
                    if (argc >= 2) {
                        int ch = static_cast<int>(argv[0].AsInt());
                        double vol = argv[1].AsFloat();
                        double fadeMs = (argc >= 3) ? argv[2].AsFloat() : 0.0;
                        return Value::MakeInt(audio::SetVolume(ch, vol, fadeMs) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::AudioIsPlaying:
                    if (argc >= 1) {
                        int ch = static_cast<int>(argv[0].AsInt());
                        return Value::MakeInt(audio::IsPlaying(ch) ? 1 : 0);
                    }
                    return Value::MakeInt(0);
                case BuiltinId::TickMs:
                    return Value::MakeUInt(GetTickCount64());
                case BuiltinId::Buf:
                    if (argc >= 1) {
                        int64_t id = argv[0].AsInt();
                        size_t sz = (argc >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 65536u;
                        return Value::MakeUInt(GetOrAllocNamedBuf(id, sz));
                    }
                    break;
                case BuiltinId::Alloc: {
                    size_t sz = (argc == 0) ? 4096u : static_cast<size_t>(argv[0].AsUInt());
                    return Value::MakeUInt(AllocAnonBuf(sz));
                }
                case BuiltinId::Memcpy:
                    if (argc >= 3) {
                        uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                        uintptr_t src = static_cast<uintptr_t>(argv[1].AsUInt());
                        uint64_t len64 = argv[2].AsUInt();
                        if (len64 == 0) return Value::MakeInt(1);
                        if (dst == 0 || src == 0 || len64 > 4u * 1024u * 1024u) return Value::MakeInt(0);
                        size_t len = static_cast<size_t>(len64);
                        std::vector<uint8_t> tmp(len);
                        if (!mem::FastRead(src, tmp.data(), len)) return Value::MakeInt(0);
                        return Value::MakeInt(mem::FastWrite(dst, tmp.data(), len) ? 1 : 0);
                    }
                    break;
                case BuiltinId::Memset:
                    if (argc >= 3) {
                        uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                        uint8_t val = static_cast<uint8_t>(argv[1].AsUInt() & 0xFFu);
                        uint64_t len64 = argv[2].AsUInt();
                        if (len64 == 0) return Value::MakeInt(1);
                        if (dst == 0 || len64 > 4u * 1024u * 1024u) return Value::MakeInt(0);
                        size_t len = static_cast<size_t>(len64);
                        std::vector<uint8_t> tmp(len, val);
                        return Value::MakeInt(mem::FastWrite(dst, tmp.data(), len) ? 1 : 0);
                    }
                    break;
                case BuiltinId::Memcmp:
                    if (argc >= 3) {
                        uintptr_t a = static_cast<uintptr_t>(argv[0].AsUInt());
                        uintptr_t b = static_cast<uintptr_t>(argv[1].AsUInt());
                        uint64_t len64 = argv[2].AsUInt();
                        if (len64 == 0) return Value::MakeInt(0);
                        if (a == 0 || b == 0 || len64 > 4u * 1024u * 1024u) return Value::MakeInt(-1);
                        size_t len = static_cast<size_t>(len64);
                        std::vector<uint8_t> ba(len), bb(len);
                        if (!mem::FastRead(a, ba.data(), len) || !mem::FastRead(b, bb.data(), len)) return Value::MakeInt(-1);
                        return Value::MakeInt(std::memcmp(ba.data(), bb.data(), len));
                    }
                    break;
                case BuiltinId::WriteHex:
                    if (argc >= 2) {
                        uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                        if (dst == 0) return Value::MakeInt(0);
                        std::vector<uint8_t> bytes;
                        if (!ParseHexBytes(argv[1].AsString(), bytes)) return Value::MakeInt(0);
                        return mem::FastWrite(dst, bytes.data(), bytes.size())
                            ? Value::MakeInt(static_cast<int64_t>(bytes.size()))
                            : Value::MakeInt(0);
                    }
                    break;
                case BuiltinId::WriteStr:
                    if (argc >= 2) {
                        uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                        std::string s = argv[1].AsString();
                        size_t maxB = (argc >= 3) ? static_cast<size_t>(argv[2].AsUInt()) : (s.size() + 1);
                        if (maxB > 0 && dst >= 0x10000) {
                            std::vector<uint8_t> buf(maxB, 0);
                            size_t copyLen = std::min(s.size(), maxB - 1);
                            std::memcpy(buf.data(), s.data(), copyLen);
                            return Value::MakeInt(mem::FastWrite(dst, buf.data(), maxB) ? 1 : 0);
                        }
                        return Value::MakeInt(0);
                    }
                    break;
                case BuiltinId::Call: {
                    std::vector<Value> callArgs(argv, argv + argc);
                    return InvokeGameFunction(callArgs, CallRetKind::Int, env);
                }
                case BuiltinId::FCall: {
                    std::vector<Value> callArgs(argv, argv + argc);
                    return InvokeGameFunction(callArgs, CallRetKind::Float32, env);
                }
                case BuiltinId::DCall: {
                    std::vector<Value> callArgs(argv, argv + argc);
                    return InvokeGameFunction(callArgs, CallRetKind::Float64, env);
                }
                case BuiltinId::ReturnVal:
                case BuiltinId::FReturnVal:
                case BuiltinId::DReturnVal:
                    if (env.cpu) {
                        Value retV = (argc == 0) ? Value::MakeInt(0) : argv[0];
#ifdef TML_X64
                        if (bid == BuiltinId::FReturnVal) {
                            float fv = static_cast<float>(retV.AsFloat());
                            std::memcpy(env.cpu->xmm[0], &fv, 4);
                        } else if (bid == BuiltinId::DReturnVal) {
                            double dv = retV.AsFloat();
                            std::memcpy(env.cpu->xmm[0], &dv, 8);
                        } else {
                            env.cpu->rax = retV.AsUInt();
                        }
                        uintptr_t retAddr = 0;
                        mem::FastRead(static_cast<uintptr_t>(env.cpu->rsp), &retAddr, sizeof(retAddr));
                        env.cpu->rsp += 8;
                        env.cpu->target = retAddr;
#else
                        if (bid == BuiltinId::FReturnVal || bid == BuiltinId::DReturnVal) {
                            env.cpu->hasFpuRet = 1;
                            env.cpu->fpuRet = (bid == BuiltinId::DReturnVal) ? retV.AsFloat() : static_cast<double>(static_cast<float>(retV.AsFloat()));
                        } else {
                            env.cpu->eax = static_cast<uint32_t>(retV.AsUInt());
                        }
                        uintptr_t retAddr = 0;
                        mem::FastRead(static_cast<uintptr_t>(env.cpu->esp), &retAddr, sizeof(retAddr));
                        uint32_t popExtra = (argc >= 2) ? static_cast<uint32_t>(argv[1].AsUInt())
                                                        : static_cast<uint32_t>(env.stackBytes);
                        env.cpu->esp += 4 + popExtra;
                        env.cpu->target = static_cast<uint32_t>(retAddr);
#endif
                        env.returnedEarly = true;
                        return retV;
                    } else if (env.leave) {
                        Value retV = (argc == 0) ? Value::MakeInt(0) : argv[0];
                        if (bid == BuiltinId::FReturnVal) {
                            WriteRegById(RegId::Fret, env, retV);
                        } else if (bid == BuiltinId::DReturnVal) {
                            WriteRegById(RegId::Dret, env, retV);
                        } else {
                            WriteRegById(RegId::Ret, env, retV);
                        }
                        env.returnedEarly = true;
                        return retV;
                    }
                    break;
                case BuiltinId::Jump:
                    if (argc >= 1) {
                        env.customJumpTarget = static_cast<uintptr_t>(argv[0].AsUInt());
                        return Value::MakeInt(1);
                    }
                    break;
                case BuiltinId::Beep: {
                    DWORD freq = argc >= 1 ? static_cast<DWORD>(argv[0].AsUInt()) : 880;
                    DWORD dur = argc >= 2 ? static_cast<DWORD>(argv[1].AsUInt()) : 70;
                    Beep(freq, dur);
                    return Value::MakeInt(1);
                }
                case BuiltinId::Log:
                    if (argc >= 1) {
                        if (n->compiledLogTmpl) {
                            std::string out;
                            out.reserve(64);
                            for (const auto& seg : n->compiledLogTmpl->segments) {
                                if (!seg.isExpr) {
                                    out += seg.text;
                                } else {
                                    Value v;
                                    bool resolved = false;
                                    if (seg.argIdx >= 0 && static_cast<size_t>(seg.argIdx) + 1 < argc) {
                                        v = argv[static_cast<size_t>(seg.argIdx) + 1];
                                        resolved = true;
                                    } else if (!seg.expr.empty()) {
                                        v = EvalNode(seg.expr.root.get(), env);
                                        resolved = true;
                                    }
                                    if (resolved) {
                                        out += FormatTemplateValue(v, seg.text);
                                    }
                                }
                            }
                            logger::LogRawLine(out);
                        } else {
                            std::string tmpl = argv[0].AsString();
                            std::vector<Value> rest(argv + 1, argv + argc);
                            logger::LogRawLine(FormatInterpolated(tmpl, env, &rest));
                        }
                        return Value::MakeInt(1);
                    }
                    break;
                default:
                    break;
            }
            return Value::MakeInt(0);
        }
    }
    return Value::MakeInt(0);
}

Value CombineAssign(TokKind op, const Value& cur, const Value& rhs) {
    if (op == TokKind::Assign) return rhs;
    if (op == TokKind::AddAssign && (cur.kind == Value::Kind::Str || rhs.kind == Value::Kind::Str)) {
        return Value::MakeStr(cur.AsString() + rhs.AsString());
    }
    bool isF = (cur.kind == Value::Kind::Float || rhs.kind == Value::Kind::Float);
    if (isF) {
        double a = cur.AsFloat(), b = rhs.AsFloat();
        bool isD = cur.isDouble || rhs.isDouble;
        auto makeF = [isD](double v) { return isD ? Value::MakeDouble(v) : Value::MakeFloat(v); };
        if (op == TokKind::AddAssign) return makeF(a + b);
        if (op == TokKind::SubAssign) return makeF(a - b);
        if (op == TokKind::MulAssign) return makeF(a * b);
        if (op == TokKind::DivAssign) return makeF(b != 0.0 ? a / b : 0.0);
    }
    int64_t a = cur.AsInt(), b = rhs.AsInt();
    switch (op) {
        case TokKind::AddAssign: return Value::MakeInt(a + b);
        case TokKind::SubAssign: return Value::MakeInt(a - b);
        case TokKind::MulAssign: return Value::MakeInt(a * b);
        case TokKind::DivAssign: return Value::MakeInt(b != 0 ? a / b : 0);
        case TokKind::OrAssign: return Value::MakeInt(a | b);
        case TokKind::AndAssign: return Value::MakeInt(a & b);
        case TokKind::XorAssign: return Value::MakeInt(a ^ b);
        default: return rhs;
    }
}

void ExecStmts(const std::vector<std::shared_ptr<StmtNode>>& stmts, ExecEnv& env) {
    for (const auto& st : stmts) {
        if (env.scriptReturned || env.returnedEarly || env.customJumpTarget != 0) break;
        switch (st->kind) {
            case StmtNode::Kind::Return:
                env.scriptReturned = true;
                return;

            case StmtNode::Kind::ExprCall:
                EvalNode(st->valueExpr.get(), env);
                break;

            case StmtNode::Kind::AssignLVal: {
                Value rhs = EvalNode(st->valueExpr.get(), env);
                if (st->lvalKind == StmtNode::LValKind::GlobalVar) {
                    if (env.vars) {
                        Value cur;
                        if (st->assignOp != TokKind::Assign) {
                            if (!st->lvalVarSlot || !ReadSlotFast(st->lvalVarSlot, cur)) {
                                env.vars->Get(st->lvalName, cur);
                            }
                        }
                        Value combined = CombineAssign(st->assignOp, cur, rhs);
                        if (st->lvalVarSlot && combined.kind != Value::Kind::Str &&
                            st->lvalVarSlot->kind.load(std::memory_order_acquire) != 2) {
                            SyncSlotFromValue(st->lvalVarSlot, combined);
                            env.vars->changeEpoch.fetch_add(1, std::memory_order_release);
                        } else {
                            env.vars->Set(st->lvalName, combined);
                        }
                    }
                } else if (st->lvalKind == StmtNode::LValKind::LocalOrReg) {
                    RegId rid = (st->lvalRegId != RegId::None) ? st->lvalRegId : ParseRegId(st->lvalName);
                    Value cur;
                    if (st->assignOp != TokKind::Assign) {
                        if (rid == RegId::None || !ReadRegById(rid, env, cur)) {
                            ReadLocal(env, st->lvalLocalSlot, st->lvalName, cur);
                        }
                    }
                    Value combined = CombineAssign(st->assignOp, cur, rhs);
                    if (rid == RegId::None || !WriteRegById(rid, env, combined)) {
                        WriteLocal(env, st->lvalLocalSlot, st->lvalName, combined);
                    }
                } else if (st->lvalKind == StmtNode::LValKind::MemDeref) {
                    uintptr_t addr = static_cast<uintptr_t>(EvalNode(st->addrExpr.get(), env).AsUInt());
                    Value cur;
                    if (st->assignOp != TokKind::Assign) {
                        ReadMemTyped(addr, st->memType, cur);
                    }
                    WriteMemTyped(addr, st->memType, CombineAssign(st->assignOp, cur, rhs));
                }
                break;
            }

            case StmtNode::Kind::If: {
                if (EvalNode(st->condExpr.get(), env).AsBool()) {
                    ExecStmts(st->thenBody, env);
                } else {
                    ExecStmts(st->elseBody, env);
                }
                break;
            }

            case StmtNode::Kind::While: {
                constexpr int kMaxLoopIter = 100000;
                int iter = 0;
                while (iter < kMaxLoopIter && EvalNode(st->condExpr.get(), env).AsBool()) {
                    ExecStmts(st->thenBody, env);
                    if (env.scriptReturned || env.returnedEarly || env.customJumpTarget != 0) break;
                    ++iter;
                }
                break;
            }
        }
    }
}

std::shared_ptr<CompiledTemplate> CompileTemplateWithLocals(
    const std::string& tmpl,
    VarStore* vars,
    const mem::SymbolTable* syms,
    std::unordered_map<std::string, uint32_t>* localMap);

void BindExprNode(
    const std::shared_ptr<ExprNode>& n,
    VarStore* vars,
    const mem::SymbolTable* syms,
    std::unordered_map<std::string, uint32_t>* localMap) {
    if (!n) return;
    switch (n->kind) {
        case ExprNode::Kind::Var:
        case ExprNode::Kind::VarAddr:
            if (vars) n->varSlot = vars->GetOrCreateSlot(n->name);
            break;
        case ExprNode::Kind::Sym: {
            uintptr_t addr = 0;
            bool found = false;
            if (syms) {
                auto it = syms->symbols.find(n->name);
                if (it != syms->symbols.end()) {
                    addr = it->second;
                    found = true;
                }
            }
            if (!found) {
                addr = ResolveSpecialSymbolAddr(n->name, vars);
                if (addr != 0) found = true;
            }
            n->hasResolvedSym = found;
            n->resolvedSymAddr = addr;
            break;
        }
        case ExprNode::Kind::Ident:
            n->regId = ParseRegId(n->name);
            if (n->regId == RegId::None && localMap) {
                auto [it, inserted] = localMap->emplace(n->name, static_cast<uint32_t>(localMap->size()));
                n->localSlot = static_cast<int32_t>(it->second);
                (void)inserted;
            }
            break;
        case ExprNode::Kind::MemDeref:
        case ExprNode::Kind::Unary:
            BindExprNode(n->lhs, vars, syms, localMap);
            break;
        case ExprNode::Kind::Binary:
            BindExprNode(n->lhs, vars, syms, localMap);
            BindExprNode(n->rhs, vars, syms, localMap);
            break;
        case ExprNode::Kind::BuiltinCall:
            n->builtinId = ParseBuiltinId(n->name);
            for (const auto& a : n->args) {
                BindExprNode(a, vars, syms, localMap);
            }
            if ((n->builtinId == BuiltinId::Log || n->builtinId == BuiltinId::StrFmt) && !n->args.empty() &&
                n->args[0]->kind == ExprNode::Kind::Literal && n->args[0]->lit.kind == Value::Kind::Str) {
                n->compiledLogTmpl = CompileTemplateWithLocals(n->args[0]->lit.s, vars, syms, localMap);
            }
            break;
        default:
            break;
    }
}

void BindStmtList(
    const std::vector<std::shared_ptr<StmtNode>>& stmts,
    VarStore* vars,
    const mem::SymbolTable* syms,
    std::unordered_map<std::string, uint32_t>& localMap) {
    for (const auto& st : stmts) {
        if (!st) continue;
        switch (st->kind) {
            case StmtNode::Kind::Return:
                break;
            case StmtNode::Kind::ExprCall:
                BindExprNode(st->valueExpr, vars, syms, &localMap);
                break;
            case StmtNode::Kind::AssignLVal:
                BindExprNode(st->valueExpr, vars, syms, &localMap);
                if (st->lvalKind == StmtNode::LValKind::GlobalVar) {
                    if (vars) st->lvalVarSlot = vars->GetOrCreateSlot(st->lvalName);
                } else if (st->lvalKind == StmtNode::LValKind::LocalOrReg) {
                    st->lvalRegId = ParseRegId(st->lvalName);
                    if (st->lvalRegId == RegId::None) {
                        auto [it, inserted] = localMap.emplace(st->lvalName, static_cast<uint32_t>(localMap.size()));
                        st->lvalLocalSlot = static_cast<int32_t>(it->second);
                        (void)inserted;
                    }
                } else if (st->lvalKind == StmtNode::LValKind::MemDeref) {
                    BindExprNode(st->addrExpr, vars, syms, &localMap);
                }
                break;
            case StmtNode::Kind::If:
            case StmtNode::Kind::While:
                BindExprNode(st->condExpr, vars, syms, &localMap);
                BindStmtList(st->thenBody, vars, syms, localMap);
                BindStmtList(st->elseBody, vars, syms, localMap);
                break;
        }
    }
}

bool ExprUsesSkipOriginal(const ExprNode* n) {
    if (!n) return false;
    if (n->kind == ExprNode::Kind::BuiltinCall) {
        BuiltinId bid = (n->builtinId != BuiltinId::Unknown) ? n->builtinId : ParseBuiltinId(n->name);
        if (bid == BuiltinId::SkipOriginal) return true;
        for (const auto& a : n->args) {
            if (ExprUsesSkipOriginal(a.get())) return true;
        }
        return false;
    }
    return ExprUsesSkipOriginal(n->lhs.get()) || ExprUsesSkipOriginal(n->rhs.get());
}

bool StmtsUseSkipOriginal(const std::vector<std::shared_ptr<StmtNode>>& stmts) {
    for (const auto& st : stmts) {
        if (!st) continue;
        if (ExprUsesSkipOriginal(st->addrExpr.get()) ||
            ExprUsesSkipOriginal(st->valueExpr.get()) ||
            ExprUsesSkipOriginal(st->condExpr.get()) ||
            StmtsUseSkipOriginal(st->thenBody) ||
            StmtsUseSkipOriginal(st->elseBody)) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<CompiledTemplate> CompileTemplateWithLocals(
    const std::string& tmpl,
    VarStore* vars,
    const mem::SymbolTable* syms,
    std::unordered_map<std::string, uint32_t>* localMap) {
    auto ct = std::make_shared<CompiledTemplate>();
    std::string litBuf;
    auto flushLit = [&]() {
        if (!litBuf.empty()) {
            CompiledTemplate::Segment seg;
            seg.isExpr = false;
            seg.text = std::move(litBuf);
            litBuf.clear();
            ct->segments.push_back(std::move(seg));
        }
    };

    for (size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] == '{') {
            size_t close = std::string::npos;
            int braceDepth = 1;
            bool inQ = false;
            char qch = 0;
            for (size_t j = i + 1; j < tmpl.size(); ++j) {
                char c = tmpl[j];
                if (inQ) {
                    if (c == '\\' && j + 1 < tmpl.size()) { ++j; continue; }
                    if (c == qch) inQ = false;
                    continue;
                }
                if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                if (c == '{') { ++braceDepth; continue; }
                if (c == '}') {
                    --braceDepth;
                    if (braceDepth == 0) { close = j; break; }
                }
            }
            if (close != std::string::npos) {
                std::string inner = Trim(tmpl.substr(i + 1, close - i - 1));
                std::string exprStr = inner;
                std::string fmt;
                size_t colon = std::string::npos;
                int depth = 0;
                inQ = false;
                qch = 0;
                for (size_t j = 0; j < inner.size(); ++j) {
                    char c = inner[j];
                    if (inQ) {
                        if (c == '\\' && j + 1 < inner.size()) { ++j; continue; }
                        if (c == qch) inQ = false;
                        continue;
                    }
                    if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                    if (c == '(' || c == '[') ++depth;
                    else if ((c == ')' || c == ']') && depth > 0) --depth;
                    else if (c == ':' && depth == 0) colon = j;
                }
                if (colon != std::string::npos) {
                    exprStr = Trim(inner.substr(0, colon));
                    fmt = Trim(inner.substr(colon + 1));
                }

                if ((!localMap || localMap->find(ToLowerAscii(exprStr)) == localMap->end()) &&
                    (EqualsIgnoreCase(exprStr, "mod_dir") ||
                     EqualsIgnoreCase(exprStr, "dll_dir") ||
                     EqualsIgnoreCase(exprStr, "exe_dir"))) {
                    litBuf += fsutil::ExpandPathMacros("{" + exprStr + "}");
                    i = close;
                    continue;
                }

                int32_t argIdx = -1;
                if (!exprStr.empty() && std::isdigit(static_cast<unsigned char>(exprStr[0]))) {
                    char* end = nullptr;
                    long idx = std::strtol(exprStr.c_str(), &end, 10);
                    if (end != exprStr.c_str() && *end == '\0' && idx >= 0) {
                        argIdx = static_cast<int32_t>(idx);
                    }
                }
                CompiledExpr ce;
                std::string err;
                if (argIdx >= 0 || CompileExpression(exprStr, ce, err)) {
                    if (!ce.empty()) BindExprNode(ce.root, vars, syms, localMap);
                    flushLit();
                    CompiledTemplate::Segment seg;
                    seg.isExpr = true;
                    seg.text = fmt;
                    seg.argIdx = argIdx;
                    seg.expr = std::move(ce);
                    ct->segments.push_back(std::move(seg));
                    i = close;
                    continue;
                }
            }
        }
        litBuf.push_back(tmpl[i]);
    }
    flushLit();
    return ct;
}

} // namespace

Value EvalExpr(const CompiledExpr& expr, ExecEnv& env) {
    return EvalNode(expr.root.get(), env);
}

void ExecProgram(const Program& prog, ExecEnv& env) {
    if (env.fastLocals == nullptr && prog.localCount > 0) {
        Value smallLocals[16];
        std::vector<Value> bigLocals;
        Value* ptr = smallLocals;
        if (prog.localCount > 16) {
            bigLocals.resize(prog.localCount);
            ptr = bigLocals.data();
        }
        env.fastLocals = ptr;
        env.fastLocalNames = &prog.localNames;
        env.fastLocalCount = prog.localCount;
        ExecStmts(prog.stmts, env);
        env.fastLocals = nullptr;
        env.fastLocalNames = nullptr;
        env.fastLocalCount = 0;
        return;
    }
    ExecStmts(prog.stmts, env);
}

void BindExpression(CompiledExpr& expr, VarStore* vars, const mem::SymbolTable* syms) {
    BindExprNode(expr.root, vars, syms, nullptr);
}

void BindProgram(Program& prog, VarStore* vars, const mem::SymbolTable* syms) {
    std::unordered_map<std::string, uint32_t> localMap;
    BindStmtList(prog.stmts, vars, syms, localMap);
    prog.localCount = static_cast<uint32_t>(localMap.size());
    prog.localNames.resize(prog.localCount);
    for (const auto& kv : localMap) {
        prog.localNames[kv.second] = kv.first;
    }
}

void BindHookPrograms(Program& onEnter, Program& onLeave, VarStore* vars, const mem::SymbolTable* syms) {
    std::unordered_map<std::string, uint32_t> localMap;
    BindStmtList(onEnter.stmts, vars, syms, localMap);
    BindStmtList(onLeave.stmts, vars, syms, localMap);
    uint32_t count = static_cast<uint32_t>(localMap.size());
    onEnter.localCount = count;
    onLeave.localCount = count;
    onEnter.localNames.resize(count);
    for (const auto& kv : localMap) {
        onEnter.localNames[kv.second] = kv.first;
    }
    onLeave.localNames = onEnter.localNames;
}

bool ProgramUsesSkipOriginal(const Program& prog) {
    return StmtsUseSkipOriginal(prog.stmts);
}

std::shared_ptr<CompiledTemplate> CompileTemplate(
    const std::string& tmpl,
    VarStore* vars,
    const mem::SymbolTable* syms) {
    return CompileTemplateWithLocals(tmpl, vars, syms, nullptr);
}

std::string FormatInterpolated(const std::string& tmpl, ExecEnv& env, const std::vector<Value>* indexedArgs) {
    std::string out;
    out.reserve(tmpl.size() + 32);
    for (size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] == '{') {
            // Find matching '}' respecting quotes and nested braces
            size_t close = std::string::npos;
            int braceDepth = 1;
            bool inQ = false;
            char qch = 0;
            for (size_t j = i + 1; j < tmpl.size(); ++j) {
                char c = tmpl[j];
                if (inQ) {
                    if (c == '\\' && j + 1 < tmpl.size()) { ++j; continue; }
                    if (c == qch) inQ = false;
                    continue;
                }
                if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                if (c == '{') { ++braceDepth; continue; }
                if (c == '}') {
                    --braceDepth;
                    if (braceDepth == 0) { close = j; break; }
                }
            }
            if (close != std::string::npos) {
                std::string inner = Trim(tmpl.substr(i + 1, close - i - 1));
                std::string exprStr = inner;
                std::string fmt;
                // Find trailing ':fmt' outside quotes and parens/brackets
                size_t colon = std::string::npos;
                int depth = 0;
                inQ = false;
                qch = 0;
                for (size_t j = 0; j < inner.size(); ++j) {
                    char c = inner[j];
                    if (inQ) {
                        if (c == '\\' && j + 1 < inner.size()) { ++j; continue; }
                        if (c == qch) inQ = false;
                        continue;
                    }
                    if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                    if (c == '(' || c == '[') ++depth;
                    else if ((c == ')' || c == ']') && depth > 0) --depth;
                    else if (c == ':' && depth == 0) colon = j;
                }
                if (colon != std::string::npos) {
                    exprStr = Trim(inner.substr(0, colon));
                    fmt = Trim(inner.substr(colon + 1));
                }

                Value v;
                bool resolved = false;
                if (indexedArgs && !exprStr.empty() && std::isdigit(static_cast<unsigned char>(exprStr[0]))) {
                    char* end = nullptr;
                    long idx = std::strtol(exprStr.c_str(), &end, 10);
                    if (end != exprStr.c_str() && *end == '\0' && idx >= 0 && static_cast<size_t>(idx) < indexedArgs->size()) {
                        v = (*indexedArgs)[static_cast<size_t>(idx)];
                        resolved = true;
                    }
                }
                if (!resolved &&
                    (EqualsIgnoreCase(exprStr, "mod_dir") ||
                     EqualsIgnoreCase(exprStr, "dll_dir") ||
                     EqualsIgnoreCase(exprStr, "exe_dir"))) {
                    v = Value::MakeStr(fsutil::ExpandPathMacros("{" + exprStr + "}"));
                    resolved = true;
                }
                if (!resolved) {
                    CompiledExpr ce;
                    std::string err;
                    if (CompileExpression(exprStr, ce, err)) {
                        v = EvalExpr(ce, env);
                        resolved = true;
                    }
                }
                if (resolved) {
                    out += FormatTemplateValue(v, fmt);
                    i = close;
                    continue;
                }
            }
        }
        out.push_back(tmpl[i]);
    }
    return out;
}

// ============================================================================
// Hook Installation & FLS Shadow Return Stack
// ============================================================================
namespace {

struct GenPin {
    std::shared_ptr<std::atomic<int32_t>> counter;
    GenPin() = default;
    explicit GenPin(std::shared_ptr<std::atomic<int32_t>> c) : counter(std::move(c)) {
        if (counter) counter->fetch_add(1, std::memory_order_acq_rel);
    }
    ~GenPin() { Release(); }
    GenPin(const GenPin&) = delete;
    GenPin& operator=(const GenPin&) = delete;
    GenPin(GenPin&& other) noexcept : counter(std::move(other.counter)) {}
    GenPin& operator=(GenPin&& other) noexcept {
        if (this != &other) {
            Release();
            counter = std::move(other.counter);
        }
        return *this;
    }
    void Release() {
        if (counter) {
            counter->fetch_sub(1, std::memory_order_acq_rel);
            counter.reset();
        }
    }
};

struct RetiredGeneration {
    uint64_t generation = 0;
    std::shared_ptr<std::atomic<int32_t>> inFlight;
    std::vector<std::shared_ptr<HookRuntime>> hooks;
};

std::mutex g_hooksMutex;
std::vector<std::shared_ptr<HookRuntime>> g_activeHooks;
uint64_t g_activeHookGen = 1;
std::shared_ptr<std::atomic<int32_t>> g_activeGenInFlight = std::make_shared<std::atomic<int32_t>>(0);
std::vector<RetiredGeneration> g_retiredGens;

struct ShadowFrame {
    std::shared_ptr<HookRuntime> rt;
    GenPin pin;
    uintptr_t entryRsp = 0;
    uintptr_t realRet = 0;
    CallAbi abi = CallAbi::Auto;
    int32_t stackBytes = 0;
    std::array<Value, 8> savedArgs;
    int savedArgCount = 0;
    std::vector<Value> fastLocals;
};

std::atomic<DWORD> g_shadowFlsIndex{FLS_OUT_OF_INDEXES};
std::mutex g_flsInitMutex;

VOID NTAPI ShadowStackFlsCallback(PVOID lpFlsData) {
    auto* stack = static_cast<std::vector<ShadowFrame>*>(lpFlsData);
    delete stack;
}

std::vector<ShadowFrame>* GetFiberShadowStack(bool create) {
    DWORD idx = g_shadowFlsIndex.load(std::memory_order_acquire);
    if (idx == FLS_OUT_OF_INDEXES) {
        if (!create) return nullptr;
        std::lock_guard<std::mutex> lock(g_flsInitMutex);
        idx = g_shadowFlsIndex.load(std::memory_order_acquire);
        if (idx == FLS_OUT_OF_INDEXES) {
            DWORD allocIdx = FlsAlloc(ShadowStackFlsCallback);
            if (allocIdx == FLS_OUT_OF_INDEXES) return nullptr;
            g_shadowFlsIndex.store(allocIdx, std::memory_order_release);
            idx = allocIdx;
        }
    }
    auto* stack = static_cast<std::vector<ShadowFrame>*>(FlsGetValue(idx));
    if (!stack && create) {
        stack = new std::vector<ShadowFrame>();
        if (!FlsSetValue(idx, stack)) {
            delete stack;
            return nullptr;
        }
    }
    return stack;
}

void CaptureArgs(ExecEnv& env, std::array<Value, 8>& outArgs, int& outCount) {
    outCount = 6;
    for (int k = 0; k < 6; ++k) {
        RegId id = static_cast<RegId>(static_cast<int>(RegId::Arg1) + k);
        Value v;
        if (!ReadRegById(id, env, v)) v = Value::MakeInt(0);
        outArgs[k] = v;
    }
}

std::string EvalCompiledTemplateStr(const CompiledTemplate& ct, ExecEnv& env) {
    std::string out;
    out.reserve(64);
    for (const auto& seg : ct.segments) {
        if (!seg.isExpr) {
            out += seg.text;
        } else if (!seg.expr.empty()) {
            Value v = EvalNode(seg.expr.root.get(), env);
            out += FormatTemplateValue(v, seg.text);
        }
    }
    return out;
}

#ifdef TML_X64
bool MapRegIdForNativeFilter(RegId rid, uint8_t& outHwReg, bool& outIs32) {
    outIs32 = false;
    switch (rid) {
        case RegId::Rax: outHwReg = 0; return true;
        case RegId::Rcx: case RegId::Arg1: outHwReg = 1; return true;
        case RegId::Rdx: case RegId::Arg2: outHwReg = 2; return true;
        case RegId::Rbx: outHwReg = 3; return true;
        case RegId::Rsp: outHwReg = 4; return true;
        case RegId::Rbp: outHwReg = 5; return true;
        case RegId::Rsi: outHwReg = 6; return true;
        case RegId::Rdi: outHwReg = 7; return true;
        case RegId::R8:  case RegId::Arg3: outHwReg = 8; return true;
        case RegId::R9:  case RegId::Arg4: outHwReg = 9; return true;
        case RegId::R10: outHwReg = 10; return true;
        case RegId::R11: outHwReg = 11; return true;
        case RegId::R12: outHwReg = 12; return true;
        case RegId::R13: outHwReg = 13; return true;
        case RegId::R14: outHwReg = 14; return true;
        case RegId::R15: outHwReg = 15; return true;
        case RegId::Eax: outHwReg = 0; outIs32 = true; return true;
        case RegId::Ecx: outHwReg = 1; outIs32 = true; return true;
        case RegId::Edx: outHwReg = 2; outIs32 = true; return true;
        case RegId::Ebx: outHwReg = 3; outIs32 = true; return true;
        case RegId::Esp: outHwReg = 4; outIs32 = true; return true;
        case RegId::Ebp: outHwReg = 5; outIs32 = true; return true;
        case RegId::Esi: outHwReg = 6; outIs32 = true; return true;
        case RegId::Edi: outHwReg = 7; outIs32 = true; return true;
        case RegId::R8d: outHwReg = 8; outIs32 = true; return true;
        case RegId::R9d: outHwReg = 9; outIs32 = true; return true;
        case RegId::R10d: outHwReg = 10; outIs32 = true; return true;
        case RegId::R11d: outHwReg = 11; outIs32 = true; return true;
        case RegId::R12d: outHwReg = 12; outIs32 = true; return true;
        case RegId::R13d: outHwReg = 13; outIs32 = true; return true;
        case RegId::R14d: outHwReg = 14; outIs32 = true; return true;
        case RegId::R15d: outHwReg = 15; outIs32 = true; return true;
        default: return false;
    }
}

bool FlattenAndClauses(const ExprNode* n, std::vector<const ExprNode*>& out) {
    if (!n) return false;
    if (n->kind == ExprNode::Kind::Binary && n->op == TokKind::AndAnd) {
        return FlattenAndClauses(n->lhs.get(), out) && FlattenAndClauses(n->rhs.get(), out);
    }
    out.push_back(n);
    return out.size() <= 8;
}

bool TryEmitNativeFilterStub(
    const CompiledExpr& filter,
    VarStore* vars,
    HookRuntime* rt,
    uint8_t* cave,
    size_t maxBytes,
    uintptr_t trampolineVa,
    size_t& outWritten) {
    outWritten = 0;
    if (filter.empty() || !cave || maxBytes < 64) return false;

    static_assert(offsetof(VarLiveSlot, iVal) < 128 && offsetof(VarLiveSlot, kind) < 128,
                  "VarLiveSlot offsets must fit in disp8");

    std::vector<const ExprNode*> clauses;
    if (!FlattenAndClauses(filter.root.get(), clauses) || clauses.empty()) return false;

    struct ParsedClause {
        const ExprNode* lhs = nullptr;
        bool isVar = false;
        VarLiveSlot* slot = nullptr;
        uint8_t hwReg = 0;
        bool is32 = false;
        TokKind cmpOp = TokKind::Ne;
        int64_t immVal = 0;
        uint8_t cc = 0;
    };

    auto invSignedCc = [](TokKind op, uint8_t& cc) -> bool {
        switch (op) {
            case TokKind::Eq: cc = 0x5; return true; // jne
            case TokKind::Ne: cc = 0x4; return true; // je
            case TokKind::Lt: cc = 0xD; return true; // jge
            case TokKind::Le: cc = 0xF; return true; // jg
            case TokKind::Gt: cc = 0xE; return true; // jle
            case TokKind::Ge: cc = 0xC; return true; // jl
            default: return false;
        }
    };
    auto invUnsignedCc = [](TokKind op, uint8_t& cc) -> bool {
        switch (op) {
            case TokKind::Eq: cc = 0x5; return true; // jne
            case TokKind::Ne: cc = 0x4; return true; // je
            case TokKind::Lt: cc = 0x3; return true; // jae
            case TokKind::Le: cc = 0x7; return true; // ja
            case TokKind::Gt: cc = 0x6; return true; // jbe
            case TokKind::Ge: cc = 0x2; return true; // jb
            default: return false;
        }
    };
    auto flipCmpOp = [](TokKind op) -> TokKind {
        switch (op) {
            case TokKind::Lt: return TokKind::Gt;
            case TokKind::Le: return TokKind::Ge;
            case TokKind::Gt: return TokKind::Lt;
            case TokKind::Ge: return TokKind::Le;
            default: return op;
        }
    };

    std::vector<ParsedClause> parsed;
    parsed.reserve(clauses.size());
    uint16_t usedRegsMask = 0;
    bool needScratchA = false;
    bool needScratchB = false;

    for (const ExprNode* cl : clauses) {
        ParsedClause pc;
        if (cl->kind == ExprNode::Kind::Var) {
            pc.lhs = cl;
            pc.cmpOp = TokKind::Ne;
            pc.immVal = 0;
        } else if (cl->kind == ExprNode::Kind::Unary && cl->op == TokKind::Bang && cl->lhs &&
                   cl->lhs->kind == ExprNode::Kind::Var) {
            pc.lhs = cl->lhs.get();
            pc.cmpOp = TokKind::Eq;
            pc.immVal = 0;
        } else if (cl->kind == ExprNode::Kind::Binary && cl->lhs && cl->rhs &&
                   cl->rhs->kind == ExprNode::Kind::Literal && cl->rhs->lit.kind == Value::Kind::Int) {
            pc.lhs = cl->lhs.get();
            pc.cmpOp = cl->op;
            pc.immVal = cl->rhs->lit.i;
        } else if (cl->kind == ExprNode::Kind::Binary && cl->lhs && cl->rhs &&
                   cl->lhs->kind == ExprNode::Kind::Literal && cl->lhs->lit.kind == Value::Kind::Int) {
            pc.lhs = cl->rhs.get();
            pc.cmpOp = flipCmpOp(cl->op);
            pc.immVal = cl->lhs->lit.i;
        } else {
            return false;
        }

        if (pc.lhs->kind == ExprNode::Kind::Ident) {
            RegId rid = (pc.lhs->regId != RegId::None) ? pc.lhs->regId : ParseRegId(pc.lhs->name);
            if (rid == RegId::Rsp || rid == RegId::Esp) return false;
            if (!MapRegIdForNativeFilter(rid, pc.hwReg, pc.is32)) return false;
            if (pc.is32) {
                if (pc.immVal < 0 || pc.immVal > 0xFFFFFFFFLL) return false;
                if (!invUnsignedCc(pc.cmpOp, pc.cc)) return false;
            } else {
                if (!invSignedCc(pc.cmpOp, pc.cc)) return false;
                if (pc.immVal < INT32_MIN || pc.immVal > INT32_MAX) {
                    needScratchA = true;
                }
            }
            usedRegsMask |= static_cast<uint16_t>(1u << pc.hwReg);
        } else if (pc.lhs->kind == ExprNode::Kind::Var) {
            pc.isVar = true;
            pc.slot = pc.lhs->varSlot ? pc.lhs->varSlot : (vars ? vars->GetOrCreateSlot(pc.lhs->name) : nullptr);
            if (!pc.slot) return false;
            // Guardrail 3: fall back cleanly to native_filter=0 for float or string slots.
            if (pc.slot->kind.load(std::memory_order_acquire) != 0) return false;
            if (!invSignedCc(pc.cmpOp, pc.cc)) return false;
            needScratchA = true;
            if (pc.immVal < INT32_MIN || pc.immVal > INT32_MAX) {
                needScratchB = true;
            }
        } else {
            return false;
        }

        parsed.push_back(pc);
    }

    // Choose scratch registers from volatile GPRs first, skipping RSP(4) and R12(12)
    // (avoiding SIB bytes) and any register referenced by filter clauses.
    static constexpr uint8_t kScratchCandidates[] = {11, 10, 0, 1, 2, 8, 9, 3, 6, 7, 5, 13, 14, 15};
    uint8_t scratchA = 0xFF;
    uint8_t scratchB = 0xFF;
    if (needScratchA) {
        for (uint8_t r : kScratchCandidates) {
            if ((usedRegsMask & (1u << r)) == 0) { scratchA = r; break; }
        }
        if (scratchA == 0xFF) return false;
    }
    if (needScratchB) {
        for (uint8_t r : kScratchCandidates) {
            if (r != scratchA && (usedRegsMask & (1u << r)) == 0) { scratchB = r; break; }
        }
        if (scratchB == 0xFF) return false;
    }

    uint8_t buf[384];
    if (maxBytes > sizeof(buf)) maxBytes = sizeof(buf);
    size_t p = 0;
    const uintptr_t caveVa = reinterpret_cast<uintptr_t>(cave);
    std::vector<size_t> missRelPatches;

    auto emitU8 = [&](uint8_t v) {
        if (p + 1 > maxBytes) return false;
        buf[p++] = v;
        return true;
    };
    auto emitU32 = [&](uint32_t v) {
        if (p + 4 > maxBytes) return false;
        std::memcpy(buf + p, &v, 4);
        p += 4;
        return true;
    };
    auto emitU64 = [&](uint64_t v) {
        if (p + 8 > maxBytes) return false;
        std::memcpy(buf + p, &v, 8);
        p += 8;
        return true;
    };
    auto emitPush = [&](uint8_t r) {
        if (r >= 8 && !emitU8(0x41)) return false;
        return emitU8(static_cast<uint8_t>(0x50 | (r & 7)));
    };
    auto emitPop = [&](uint8_t r) {
        if (r >= 8 && !emitU8(0x41)) return false;
        return emitU8(static_cast<uint8_t>(0x58 | (r & 7)));
    };
    auto emitMovRegImm64 = [&](uint8_t r, uint64_t imm) {
        if (!emitU8(static_cast<uint8_t>(0x48 | ((r >= 8) ? 1 : 0)))) return false;
        if (!emitU8(static_cast<uint8_t>(0xB8 | (r & 7)))) return false;
        return emitU64(imm);
    };
    auto emitInvJcc = [&](uint8_t cc) {
        if (p + 6 > maxBytes) return false;
        buf[p++] = 0x0F;
        buf[p++] = static_cast<uint8_t>(0x80 | cc);
        missRelPatches.push_back(p);
        return emitU32(0);
    };

    if (!emitU8(0x9C)) return false; // pushfq
    if (needScratchA && !emitPush(scratchA)) return false;
    if (needScratchB && !emitPush(scratchB)) return false;

    for (const ParsedClause& pc : parsed) {
        if (!pc.isVar) {
            if (pc.is32) {
                bool shortImm = (pc.immVal <= 127);
                if (pc.hwReg >= 8 && !emitU8(0x41)) return false;
                if (!emitU8(shortImm ? 0x83 : 0x81)) return false;
                if (!emitU8(static_cast<uint8_t>(0xF8 | (pc.hwReg & 7)))) return false;
                if (shortImm) {
                    if (!emitU8(static_cast<uint8_t>(pc.immVal))) return false;
                } else {
                    if (!emitU32(static_cast<uint32_t>(pc.immVal))) return false;
                }
            } else if (pc.immVal >= INT32_MIN && pc.immVal <= INT32_MAX) {
                int32_t imm32 = static_cast<int32_t>(pc.immVal);
                bool shortImm = (imm32 >= -128 && imm32 <= 127);
                uint8_t rex = static_cast<uint8_t>(0x48 | ((pc.hwReg >= 8) ? 1 : 0));
                if (!emitU8(rex)) return false;
                if (!emitU8(shortImm ? 0x83 : 0x81)) return false;
                if (!emitU8(static_cast<uint8_t>(0xF8 | (pc.hwReg & 7)))) return false;
                if (shortImm) {
                    if (!emitU8(static_cast<uint8_t>(static_cast<int8_t>(imm32)))) return false;
                } else {
                    if (!emitU32(static_cast<uint32_t>(imm32))) return false;
                }
            } else {
                // Full 64-bit integer constant: mov scratchA, imm64; cmp reg64, scratchA
                if (!emitMovRegImm64(scratchA, static_cast<uint64_t>(pc.immVal))) return false;
                uint8_t rex = static_cast<uint8_t>(
                    0x48 | ((scratchA >= 8) ? 4 : 0) | ((pc.hwReg >= 8) ? 1 : 0));
                if (!emitU8(rex)) return false;
                if (!emitU8(0x39)) return false;
                if (!emitU8(static_cast<uint8_t>(0xC0 | ((scratchA & 7) << 3) | (pc.hwReg & 7)))) return false;
            }
            if (!emitInvJcc(pc.cc)) return false;
        } else {
            // Load absolute 64-bit VarLiveSlot address into scratchA (no ±2 GB assumption).
            if (!emitMovRegImm64(scratchA, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pc.slot)))) return false;

            // Runtime kind guard: cmp byte ptr [scratchA + offsetof(VarLiveSlot, kind)], 0; jne .miss
            if (scratchA >= 8 && !emitU8(0x41)) return false;
            if (!emitU8(0x80)) return false;
            if (!emitU8(static_cast<uint8_t>(0x78 | (scratchA & 7)))) return false;
            if (!emitU8(static_cast<uint8_t>(offsetof(VarLiveSlot, kind)))) return false;
            if (!emitU8(0x00)) return false;
            if (!emitInvJcc(0x5)) return false; // jne .miss

            if (pc.immVal >= INT32_MIN && pc.immVal <= INT32_MAX) {
                int32_t imm32 = static_cast<int32_t>(pc.immVal);
                bool shortImm = (imm32 >= -128 && imm32 <= 127);
                uint8_t rex = static_cast<uint8_t>(0x48 | ((scratchA >= 8) ? 1 : 0));
                if (!emitU8(rex)) return false;
                if (!emitU8(shortImm ? 0x83 : 0x81)) return false;
                if (!emitU8(static_cast<uint8_t>(0x78 | (scratchA & 7)))) return false;
                if (!emitU8(static_cast<uint8_t>(offsetof(VarLiveSlot, iVal)))) return false;
                if (shortImm) {
                    if (!emitU8(static_cast<uint8_t>(static_cast<int8_t>(imm32)))) return false;
                } else {
                    if (!emitU32(static_cast<uint32_t>(imm32))) return false;
                }
            } else {
                // Full 64-bit integer constant: mov scratchB, imm64; cmp qword ptr [scratchA + iVal], scratchB
                if (!emitMovRegImm64(scratchB, static_cast<uint64_t>(pc.immVal))) return false;
                uint8_t rex = static_cast<uint8_t>(
                    0x48 | ((scratchB >= 8) ? 4 : 0) | ((scratchA >= 8) ? 1 : 0));
                if (!emitU8(rex)) return false;
                if (!emitU8(0x39)) return false;
                if (!emitU8(static_cast<uint8_t>(0x40 | ((scratchB & 7) << 3) | (scratchA & 7)))) return false;
                if (!emitU8(static_cast<uint8_t>(offsetof(VarLiveSlot, iVal)))) return false;
            }
            if (!emitInvJcc(pc.cc)) return false;
        }
    }

    // Pass path: restore scratchB/scratchA/flags, then push rax; mov rax, &rt->thunkAbi; jmp TML_HookEnterThunk
    if (needScratchB && !emitPop(scratchB)) return false;
    if (needScratchA && !emitPop(scratchA)) return false;
    if (!emitU8(0x9D)) return false; // popfq
    if (p + 25 > maxBytes) return false;
    buf[p++] = 0x50; // push rax
    buf[p++] = 0x48;
    buf[p++] = 0xB8;
    if (!emitU64(reinterpret_cast<uintptr_t>(&rt->thunkAbi))) return false;
    mem::EmitJmpAbs(buf + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
    p += 14;

    // Miss path: restore scratchB/scratchA/flags, then jump to trampoline
    size_t missPos = p;
    for (size_t off : missRelPatches) {
        int32_t rel = static_cast<int32_t>(static_cast<intptr_t>(missPos) - static_cast<intptr_t>(off + 4));
        std::memcpy(buf + off, &rel, 4);
    }
    if (needScratchB && !emitPop(scratchB)) return false;
    if (needScratchA && !emitPop(scratchA)) return false;
    if (!emitU8(0x9D)) return false; // popfq
    if (p + 14 > maxBytes) return false;
    uintptr_t missFrom = caveVa + p;
    if (mem::EmitJmpRel32(buf + p, missFrom, trampolineVa)) {
        p += 5;
    } else {
        mem::EmitJmpAbs(buf + p, trampolineVa);
        p += 14;
    }

    std::memcpy(cave, buf, p);
    outWritten = p;
    return true;
}
#endif

} // namespace

bool InstallHookRuntime(const std::shared_ptr<HookRuntime>& rt, std::string& outError) {
    if (!rt || rt->hookAddr == 0) {
        outError = "invalid hook target address";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_hooksMutex);
        rt->generation = g_activeHookGen;
        rt->genInFlight = g_activeGenInFlight;
        rt->thunkAbi.rt = rt.get();
        rt->thunkAbi.inFlight = g_activeGenInFlight.get();
    }

    if (rt->isCallSite) {
        uint8_t op = 0;
        int32_t rel = 0;
        if (!mem::SafeRead(rt->hookAddr, &op, 1) || !mem::SafeRead(rt->hookAddr + 1, &rel, 4) || op != 0xE8) {
            outError = "call_site=true target is not an E8 rel32 CALL instruction";
            return false;
        }
        rt->stolenLen = 5;
        rt->resumeVa = rt->hookAddr + 5;
        rt->callTargetVa = static_cast<uintptr_t>(static_cast<intptr_t>(rt->resumeVa) + rel);
        rt->trampolineVa = rt->callTargetVa;

        const size_t caveSize = rt->filterExpr.empty() ? 64 : 384;
        uint8_t* cave = mem::AllocCaveNear(rt->hookAddr, caveSize);
        if (!cave) {
            outError = "AllocCaveNear failed for call_site stub";
            return false;
        }

        size_t p = 0;
        bool nativeOk = false;
#ifdef TML_X64
        if (!rt->filterExpr.empty()) {
            nativeOk = TryEmitNativeFilterStub(rt->filterExpr, rt->vars, rt.get(), cave, caveSize, rt->trampolineVa, p);
            rt->hasNativeFilter = nativeOk;
        }
#endif
        if (!nativeOk) {
            p = 0;
#ifdef TML_X64
            cave[p++] = 0x50; // push rax
            cave[p++] = 0x48; cave[p++] = 0xB8;
            uintptr_t abiPtr = reinterpret_cast<uintptr_t>(&rt->thunkAbi);
            std::memcpy(cave + p, &abiPtr, 8); p += 8;
            mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
            p += 14;
#else
            cave[p++] = 0x50; // push eax
            cave[p++] = 0xB8;
            uintptr_t abiPtr = reinterpret_cast<uintptr_t>(&rt->thunkAbi);
            std::memcpy(cave + p, &abiPtr, 4); p += 4;
            mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
            p += 5;
#endif
        }
        FlushInstructionCache(GetCurrentProcess(), cave, p);

        int32_t callRel = static_cast<int32_t>(
            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(cave)) - static_cast<intptr_t>(rt->hookAddr + 5));
        uint8_t callPatch[5] = {0xE8, 0, 0, 0, 0};
        std::memcpy(callPatch + 1, &callRel, 4);
        if (!mem::ApplyPatchBytes(rt->hookAddr, callPatch, 5, rt->name)) {
            outError = "failed writing call_site E8 patch";
            return false;
        }
    } else {
        size_t stolen = 0;
        if (!mem::ComputeStolenLength(rt->hookAddr, 5, stolen)) {
            outError = "LDE failed decoding instructions at hook site";
            return false;
        }
        rt->stolenLen = stolen;
        rt->resumeVa = rt->hookAddr + stolen;

        const bool hasFilter = !rt->filterExpr.empty();
        const size_t trampOffset = hasFilter ? 384 : 32;
        const size_t trampCap = hasFilter ? 128 : 96;
        uint8_t* cave = mem::AllocCaveNear(rt->hookAddr, trampOffset + trampCap);
        if (!cave) {
            outError = "AllocCaveNear failed for hook cave";
            return false;
        }

        uint8_t* trampBuf = cave + trampOffset;
        size_t trampWritten = 0;
        if (!mem::BuildRelocatedTrampoline(rt->hookAddr, stolen, trampBuf, trampCap, trampWritten)) {
            outError = "failed relocating stolen instructions for hook trampoline";
            return false;
        }
        rt->trampolineVa = reinterpret_cast<uintptr_t>(trampBuf);

        size_t p = 0;
        bool nativeOk = false;
#ifdef TML_X64
        if (hasFilter) {
            nativeOk = TryEmitNativeFilterStub(rt->filterExpr, rt->vars, rt.get(), cave, trampOffset, rt->trampolineVa, p);
            rt->hasNativeFilter = nativeOk;
        }
#endif
        if (!nativeOk) {
            p = 0;
#ifdef TML_X64
            cave[p++] = 0x50;
            cave[p++] = 0x48; cave[p++] = 0xB8;
            uintptr_t abiPtr = reinterpret_cast<uintptr_t>(&rt->thunkAbi);
            std::memcpy(cave + p, &abiPtr, 8); p += 8;
            mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
            p += 14;
#else
            cave[p++] = 0x50;
            cave[p++] = 0xB8;
            uintptr_t abiPtr = reinterpret_cast<uintptr_t>(&rt->thunkAbi);
            std::memcpy(cave + p, &abiPtr, 4); p += 4;
            mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
            p += 5;
#endif
        }
        FlushInstructionCache(GetCurrentProcess(), cave, trampOffset + trampWritten);

        if (!mem::PatchJumpToCave(rt->hookAddr, stolen, reinterpret_cast<uintptr_t>(cave), rt->name)) {
            outError = "failed writing E9 jump at hook site";
            return false;
        }
    }

    std::lock_guard<std::mutex> lock(g_hooksMutex);
    g_activeHooks.push_back(rt);
    return true;
}

void DeactivateAllHooks() {
    std::lock_guard<std::mutex> lock(g_hooksMutex);
    for (auto& rt : g_activeHooks) {
        rt->active.store(false, std::memory_order_release);
    }
    RetiredGeneration rg;
    rg.generation = g_activeHookGen;
    rg.inFlight = g_activeGenInFlight;
    rg.hooks = std::move(g_activeHooks);
    g_activeHooks.clear();
    g_retiredGens.push_back(std::move(rg));

    g_activeHookGen = mem::AdvanceCaveGeneration();
    g_activeGenInFlight = std::make_shared<std::atomic<int32_t>>(0);
}

void TryReclaimRetiredHooks(uint32_t maxWaitMs) {
    std::vector<RetiredGeneration> candidates;
    {
        std::lock_guard<std::mutex> lock(g_hooksMutex);
        if (g_retiredGens.empty()) return;
        candidates.swap(g_retiredGens);
    }

    uint64_t startMs = GetTickCount64();
    std::vector<RetiredGeneration> stillPending;

    for (auto& rg : candidates) {
        bool drained = false;
        while (true) {
            int32_t inflight = rg.inFlight ? rg.inFlight->load(std::memory_order_acquire) : 0;
            if (inflight <= 0) {
                drained = true;
                break;
            }
            if (maxWaitMs == 0 || (GetTickCount64() - startMs) >= maxWaitMs) {
                break;
            }
            SwitchToThread();
        }

        if (drained) {
            std::vector<mem::AddressRange> ranges = mem::GetCaveRangesForGeneration(rg.generation);
            uintptr_t thunkStart = reinterpret_cast<uintptr_t>(&TML_HookEnterThunk);
            uintptr_t thunkEnd = reinterpret_cast<uintptr_t>(&TML_HookEnterThunkEnd);
            if (thunkEnd > thunkStart) {
                ranges.push_back(mem::AddressRange{thunkStart, thunkEnd});
            }
            bool busy = mem::AreAnyThreadsInRanges(ranges, rg.inFlight.get());
            while (busy && maxWaitMs > 0 && (GetTickCount64() - startMs) < maxWaitMs) {
                SwitchToThread();
                busy = mem::AreAnyThreadsInRanges(ranges, rg.inFlight.get());
            }
            if (busy) {
                drained = false;
            }
        }

        if (drained) {
            uint64_t gen = rg.generation;
            rg.hooks.clear(); // release HookRuntime & SymbolTable refs before reclaiming caves
            mem::ReclaimCaveGeneration(gen);
        } else {
            stillPending.push_back(std::move(rg));
        }
    }

    if (!stillPending.empty()) {
        std::lock_guard<std::mutex> lock(g_hooksMutex);
        for (auto& rg : stillPending) {
            g_retiredGens.push_back(std::move(rg));
        }
    }
}

void ShutdownHookSystem() {
    TryReclaimRetiredHooks(50);
    DWORD idx = g_shadowFlsIndex.exchange(FLS_OUT_OF_INDEXES, std::memory_order_acq_rel);
    if (idx != FLS_OUT_OF_INDEXES) {
        FlsFree(idx);
    }
}

} // namespace tml::vm

extern "C" {

#ifdef TML_X64
void DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx)
#else
void __cdecl DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx)
#endif
{
    using namespace tml;
    using namespace tml::vm;
    if (!rt || !ctx) return;
    LastErrorGuard lastErrGuard;
    const uintptr_t fallbackTarget = rt->trampolineVa ? rt->trampolineVa : rt->hookAddr;

    if (!rt->active.load(std::memory_order_acquire) || !rt->liveEnabled.load(std::memory_order_acquire)) {
        ctx->target = static_cast<decltype(ctx->target)>(fallbackTarget);
        return;
    }

    ExecEnv env;
    env.vars = rt->vars;
    env.symbols = rt->symbols.get();
    env.cpu = ctx;
    env.abi = rt->abi;
    env.stackBytes = rt->stackBytes;
    env.origResumeVa = rt->resumeVa;
    env.hookSiteVa = rt->hookAddr;
    env.callSiteTarget = rt->callTargetVa;
    env.isCallSite = rt->isCallSite;

    Value smallLocals[8];
    std::vector<Value> bigLocals;
    if (rt->sharedLocalCount > 0) {
        if (rt->sharedLocalCount <= 8) {
            env.fastLocals = smallLocals;
        } else {
            bigLocals.resize(rt->sharedLocalCount);
            env.fastLocals = bigLocals.data();
        }
        env.fastLocalNames = &rt->onEnter.localNames;
        env.fastLocalCount = rt->sharedLocalCount;
    }

    if (!rt->hasNativeFilter && !rt->filterExpr.empty()) {
        if (!EvalExpr(rt->filterExpr, env).AsBool()) {
            ctx->target = static_cast<decltype(ctx->target)>(fallbackTarget);
            return;
        }
    }

    if (rt->isTraceOnly) {
        bool condOk = true;
        if (!rt->traceCondition.empty()) {
            condOk = EvalExpr(rt->traceCondition, env).AsBool();
        }
        if (condOk) {
            uint64_t now = GetTickCount64();
            bool throttleOk = (rt->traceThrottleMs == 0) ||
                              (now - rt->traceLastTickMs.load(std::memory_order_relaxed) >= rt->traceThrottleMs);
            if (throttleOk) {
                uint32_t hit = rt->traceHits.load(std::memory_order_relaxed);
                if (rt->traceMaxHits == 0 || hit < rt->traceMaxHits) {
                    rt->traceHits.fetch_add(1, std::memory_order_relaxed);
                    rt->traceLastTickMs.store(now, std::memory_order_relaxed);
                    std::string formatted = rt->traceCompiledMsg
                        ? EvalCompiledTemplateStr(*rt->traceCompiledMsg, env)
                        : FormatInterpolated(rt->traceMessageTemplate, env);
                    logger::LogRawLine("[TRACE:" + rt->name + " #" + std::to_string(hit + 1) + "] " + formatted);
                    if (rt->traceStackFrames > 0) {
                        void* frames[16] = {};
                        USHORT maxF = static_cast<USHORT>(std::min<uint32_t>(rt->traceStackFrames, 16));
                        USHORT cap = RtlCaptureStackBackTrace(1, maxF, frames, nullptr);
                        for (USHORT f = 0; f < cap; ++f) {
                            logger::LogRawLine("  frame[" + std::to_string(f) + "] = 0x" +
                                               [&]() {
                                                   char b[32];
                                                   _snprintf_s(b, sizeof(b), _TRUNCATE, "%llX",
                                                               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[f])));
                                                   return std::string(b);
                                               }());
                        }
                    }
                }
            }
        }
        ctx->target = static_cast<decltype(ctx->target)>(fallbackTarget);
        return;
    }

    if (!rt->onEnter.empty()) {
        ExecProgram(rt->onEnter, env);
    }

    if (env.returnedEarly) {
        // ctx->target & ctx->rsp/esp already updated by return_val / freturn_val / dreturn_val
        if (ctx->target == 0) {
            ctx->target = static_cast<decltype(ctx->target)>(fallbackTarget);
        }
        return;
    }
    if (env.customJumpTarget != 0) {
        ctx->target = static_cast<decltype(ctx->target)>(env.customJumpTarget);
        return;
    }
    if (env.skippedOriginal) {
        const uintptr_t skipTarget = rt->resumeVa ? rt->resumeVa : fallbackTarget;
        ctx->target = static_cast<decltype(ctx->target)>(skipTarget);
        return;
    }

    if (!rt->onLeave.empty()) {
#ifdef TML_X64
        uintptr_t curRsp = static_cast<uintptr_t>(ctx->rsp);
#else
        uintptr_t curRsp = static_cast<uintptr_t>(ctx->esp);
#endif
        auto* stack = GetFiberShadowStack(true);
        if (stack) {
            // Pop stale unwound frames (if an exception/longjmp skipped previous returns on this fiber)
            while (!stack->empty() && stack->back().entryRsp < curRsp) {
                stack->pop_back();
            }
            uintptr_t realRet = 0;
            if (mem::FastRead(curRsp, &realRet, sizeof(realRet)) && realRet != 0) {
                ShadowFrame frame;
                frame.rt = rt->shared_from_this();
                frame.pin = GenPin(rt->genInFlight);
                frame.entryRsp = curRsp;
                frame.realRet = realRet;
                frame.abi = rt->abi;
                frame.stackBytes = rt->stackBytes;
                if (env.fastLocalCount > 0 && env.fastLocals) {
                    frame.fastLocals.assign(env.fastLocals, env.fastLocals + env.fastLocalCount);
                }
                CaptureArgs(env, frame.savedArgs, frame.savedArgCount);

                uintptr_t leaveThunk = reinterpret_cast<uintptr_t>(&TML_HookLeaveThunk);
                if (mem::FastWrite(curRsp, &leaveThunk, sizeof(leaveThunk))) {
                    stack->push_back(std::move(frame));
                }
            }
        }
    }

    ctx->target = static_cast<decltype(ctx->target)>(fallbackTarget);
}

#ifdef TML_X64
void DispatchHookLeave(tml::vm::LeaveContext* lctx)
#else
void __cdecl DispatchHookLeave(tml::vm::LeaveContext* lctx)
#endif
{
    using namespace tml::vm;
    if (!lctx) return;
    tml::LastErrorGuard lastErrGuard;

#ifdef TML_X64
    const uintptr_t expectedEntryRsp = reinterpret_cast<uintptr_t>(lctx) + 0x50;
#else
    const uintptr_t expectedEntryRsp = reinterpret_cast<uintptr_t>(lctx) + 0x68;
#endif

    auto* stack = GetFiberShadowStack(false);
    if (!stack || stack->empty()) {
        tml::logger::LogError("DispatchHookLeave: empty FLS shadow stack (expectedRsp=0x%llX)",
                              static_cast<unsigned long long>(expectedEntryRsp));
        return;
    }

#ifdef TML_X64
    while (!stack->empty() && stack->back().entryRsp < expectedEntryRsp) {
        stack->pop_back();
    }
    if (stack->empty() || stack->back().entryRsp != expectedEntryRsp) {
        uintptr_t topRsp = stack->empty() ? 0 : stack->back().entryRsp;
        tml::logger::LogError("DispatchHookLeave: RSP mismatch (expected=0x%llX, top=0x%llX)",
                              static_cast<unsigned long long>(expectedEntryRsp),
                              static_cast<unsigned long long>(topRsp));
        return;
    }
    ShadowFrame frame = std::move(stack->back());
    stack->pop_back();
#else
    size_t matchIdx = stack->size();
    for (size_t i = stack->size(); i > 0; --i) {
        const auto& cand = (*stack)[i - 1];
        if (cand.entryRsp + static_cast<uintptr_t>(cand.stackBytes) == expectedEntryRsp) {
            matchIdx = i - 1;
            break;
        }
    }
    if (matchIdx == stack->size()) {
        for (size_t i = stack->size(); i > 0; --i) {
            const auto& cand = (*stack)[i - 1];
            if (cand.entryRsp <= expectedEntryRsp && (expectedEntryRsp - cand.entryRsp) <= 256) {
                matchIdx = i - 1;
                break;
            }
        }
    }
    if (matchIdx == stack->size()) {
        uintptr_t topEsp = stack->back().entryRsp;
        tml::logger::LogError("DispatchHookLeave: ESP mismatch (expected=0x%llX, top=0x%llX)",
                              static_cast<unsigned long long>(expectedEntryRsp),
                              static_cast<unsigned long long>(topEsp));
        return;
    }
    ShadowFrame frame = std::move((*stack)[matchIdx]);
    stack->resize(matchIdx);
#endif

    lctx->realRet = static_cast<decltype(lctx->realRet)>(frame.realRet);

    if (frame.rt && !frame.rt->onLeave.empty()) {
        ExecEnv env;
        env.vars = frame.rt->vars;
        env.symbols = frame.rt->symbols.get();
        env.leave = lctx;
        env.abi = frame.abi;
        env.stackBytes = frame.stackBytes;
        if (!frame.fastLocals.empty()) {
            env.fastLocals = frame.fastLocals.data();
            env.fastLocalNames = &frame.rt->onLeave.localNames;
            env.fastLocalCount = static_cast<uint32_t>(frame.fastLocals.size());
        }
        env.savedArgs = &frame.savedArgs;
        env.savedArgCount = frame.savedArgCount;
        ExecProgram(frame.rt->onLeave, env);
    }
}

} // extern "C"
