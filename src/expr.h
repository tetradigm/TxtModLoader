#pragma once

#include "common.h"
#include "memory.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_map>

namespace tml::vm {

enum class CallAbi : uint8_t {
    Auto = 0, // x64 unified fastcall; x86 cdecl
    Cdecl = 1,
    Stdcall = 2,
    Thiscall = 3,
    Fastcall = 4,
};

#ifdef TML_X64
struct alignas(16) CpuContext {
    uint64_t rax;        // 0x00
    uint64_t rbx;        // 0x08
    uint64_t rcx;        // 0x10
    uint64_t rdx;        // 0x18
    uint64_t rsi;        // 0x20
    uint64_t rdi;        // 0x28
    uint64_t rbp;        // 0x30
    uint64_t rsp;        // 0x38
    uint64_t r8;         // 0x40
    uint64_t r9;         // 0x48
    uint64_t r10;        // 0x50
    uint64_t r11;        // 0x58
    uint64_t r12;        // 0x60
    uint64_t r13;        // 0x68
    uint64_t r14;        // 0x70
    uint64_t r15;        // 0x78
    uint64_t rflags;     // 0x80
    uint64_t target;     // 0x88
    uint8_t xmm[16][16]; // 0x90
};
static_assert(sizeof(CpuContext) == 0x190, "CpuContext x64 size mismatch");
static_assert(offsetof(CpuContext, rsp) == 0x38, "CpuContext x64 rsp offset");
static_assert(offsetof(CpuContext, target) == 0x88, "CpuContext x64 target offset");
static_assert(offsetof(CpuContext, xmm) == 0x90, "CpuContext x64 xmm offset");

struct alignas(16) LeaveContext {
    uint64_t rax;      // 0x00
    uint64_t rdx;      // 0x08
    uint64_t rflags;   // 0x10
    uint64_t realRet;  // 0x18
    uint8_t xmm0[16];  // 0x20
    uint8_t xmm1[16];  // 0x30
};
static_assert(sizeof(LeaveContext) == 0x40, "LeaveContext x64 size mismatch");
static_assert(offsetof(LeaveContext, realRet) == 0x18, "LeaveContext x64 realRet offset");
#else
struct alignas(16) CpuContext {
    uint32_t eax;       // 0x00
    uint32_t ebx;       // 0x04
    uint32_t ecx;       // 0x08
    uint32_t edx;       // 0x0C
    uint32_t esi;       // 0x10
    uint32_t edi;       // 0x14
    uint32_t ebp;       // 0x18
    uint32_t esp;       // 0x1C
    uint32_t eflags;    // 0x20
    uint32_t target;    // 0x24
    uint32_t hasFpuRet; // 0x28
    uint32_t padFpu;    // 0x2C
    double fpuRet;      // 0x30
    uint64_t padFpu2;   // 0x38
    uint8_t xmm[8][16]; // 0x40
};
static_assert(sizeof(CpuContext) == 0xC0, "CpuContext x86 size mismatch");
static_assert(offsetof(CpuContext, esp) == 0x1C, "CpuContext x86 esp offset");
static_assert(offsetof(CpuContext, target) == 0x24, "CpuContext x86 target offset");
static_assert(offsetof(CpuContext, fpuRet) == 0x30, "CpuContext x86 fpuRet offset");
static_assert(offsetof(CpuContext, xmm) == 0x40, "CpuContext x86 xmm offset");

struct alignas(16) LeaveContext {
    uint32_t eax;       // 0x00
    uint32_t edx;       // 0x04
    uint32_t eflags;    // 0x08
    uint32_t realRet;   // 0x0C
    uint32_t hasFpuRet; // 0x10 (1 = float32, 2 = float64)
    float fpuRet;       // 0x14
    double fpuRetD;     // 0x18
    uint8_t xmm0[16];   // 0x20
    uint8_t xmm1[16];   // 0x30
};
static_assert(sizeof(LeaveContext) == 0x40, "LeaveContext x86 size mismatch");
static_assert(offsetof(LeaveContext, realRet) == 0x0C, "LeaveContext x86 realRet offset");
static_assert(offsetof(LeaveContext, fpuRetD) == 0x18, "LeaveContext x86 fpuRetD offset");
#endif

struct Value {
    enum class Kind : uint8_t { Int, Float, Str };
    Kind kind = Kind::Int;
    bool isDouble = false;
    int64_t i = 0;
    double f = 0.0;
    std::string s;

    static Value MakeInt(int64_t v) { Value r; r.kind = Kind::Int; r.i = v; return r; }
    static Value MakeUInt(uint64_t v) { Value r; r.kind = Kind::Int; r.i = static_cast<int64_t>(v); return r; }
    static Value MakeFloat(double v) { Value r; r.kind = Kind::Float; r.f = v; r.isDouble = false; return r; }
    static Value MakeDouble(double v) { Value r; r.kind = Kind::Float; r.f = v; r.isDouble = true; return r; }
    static Value MakeStr(std::string v) { Value r; r.kind = Kind::Str; r.s = std::move(v); return r; }

    bool AsBool() const {
        if (kind == Kind::Int) return i != 0;
        if (kind == Kind::Float) return f != 0.0;
        return !s.empty();
    }
    int64_t AsInt() const {
        if (kind == Kind::Int) return i;
        if (kind == Kind::Float) return static_cast<int64_t>(f);
        return _strtoi64(s.c_str(), nullptr, 0);
    }
    uint64_t AsUInt() const {
        if (kind == Kind::Int) return static_cast<uint64_t>(i);
        if (kind == Kind::Float) return static_cast<uint64_t>(f);
        return _strtoui64(s.c_str(), nullptr, 0);
    }
    double AsFloat() const {
        if (kind == Kind::Float) return f;
        if (kind == Kind::Int) return static_cast<double>(i);
        return std::strtod(s.c_str(), nullptr);
    }
    std::string AsString() const;
};

struct alignas(16) VarLiveSlot {
    std::atomic<uint64_t> primary{0};  // +0x00: int64 for Int; zero-ext f32 bits for Float
    std::atomic<int64_t>  iVal{0};     // +0x08: signed int64 value
    std::atomic<uint32_t> f32Bits{0};  // +0x10: float32 bits
    std::atomic<uint8_t>  kind{0};     // +0x14: 0=Int, 1=Float, 2=Str
    std::atomic<uint8_t>  isDouble{0}; // +0x15: 0=f32, 1=f64
    uint16_t pad = 0;                  // +0x16
    std::atomic<uint64_t> f64Bits{0};  // +0x18: double64 bits
};
static_assert(sizeof(VarLiveSlot) == 32, "VarLiveSlot size mismatch");

struct VarStore {
    std::mutex mutex;
    std::unordered_map<std::string, Value> globals; // lowercase name without $
    std::unordered_map<std::string, VarLiveSlot*> slots; // persistent live slots, never freed
    std::atomic<uint64_t> changeEpoch{1};

    void Clear();
    void Set(const std::string& name, const Value& v);
    bool Get(const std::string& name, Value& out);
    VarLiveSlot* GetOrCreateSlot(const std::string& name);
    VarLiveSlot* FindSlot(const std::string& name);
    std::vector<std::pair<std::string, Value>> SnapshotAll();
    uint64_t GetChangeEpoch() const { return changeEpoch.load(std::memory_order_acquire); }
};

uintptr_t GetOrAllocNamedBuf(int64_t id, size_t minSize = 65536u);

// AST nodes for compiled expressions and statements
struct ExprNode;
struct StmtNode;
struct CompiledTemplate;

struct Program {
    std::vector<std::shared_ptr<StmtNode>> stmts;
    uint32_t localCount = 0;
    std::vector<std::string> localNames;
    bool empty() const { return stmts.empty(); }
};

struct CompiledExpr {
    std::shared_ptr<ExprNode> root;
    bool empty() const { return root == nullptr; }
};

bool CompileExpression(const std::string& src, CompiledExpr& out, std::string& outError);
bool CompileProgram(const std::string& src, Program& out, std::string& outError);
std::shared_ptr<CompiledTemplate> CompileTemplate(
    const std::string& tmpl,
    VarStore* vars,
    const mem::SymbolTable* syms);

void BindExpression(CompiledExpr& expr, VarStore* vars, const mem::SymbolTable* syms);
void BindProgram(Program& prog, VarStore* vars, const mem::SymbolTable* syms);
void BindHookPrograms(Program& onEnter, Program& onLeave, VarStore* vars, const mem::SymbolTable* syms);
bool ProgramUsesSkipOriginal(const Program& prog);

// Standalone evaluation (used for `[Patch] if = ...`, `[Patch] u32 = ...`, `[Tick]`, `[Hotkey]`)
struct ExecEnv {
    VarStore* vars = nullptr;
    const mem::SymbolTable* symbols = nullptr;
    CpuContext* cpu = nullptr;
    LeaveContext* leave = nullptr;
    CallAbi abi = CallAbi::Auto;
    int32_t stackBytes = 0; // x86 stdcall/thiscall return_val stack cleanup
    uintptr_t origResumeVa = 0;
    uintptr_t hookSiteVa = 0;
    uintptr_t callSiteTarget = 0;
    bool isCallSite = false;
    Value* fastLocals = nullptr;
    const std::vector<std::string>* fastLocalNames = nullptr;
    uint32_t fastLocalCount = 0;
    std::unordered_map<std::string, Value>* dynamicLocals = nullptr;
    std::array<Value, 8>* savedArgs = nullptr;
    int savedArgCount = 0;

    bool scriptReturned = false;
    bool returnedEarly = false;
    bool skippedOriginal = false;
    uintptr_t customJumpTarget = 0;

    ExecEnv() = default;
    ~ExecEnv() { delete dynamicLocals; }
    ExecEnv(const ExecEnv&) = delete;
    ExecEnv& operator=(const ExecEnv&) = delete;
};

Value EvalExpr(const CompiledExpr& expr, ExecEnv& env);
void ExecProgram(const Program& prog, ExecEnv& env);

// Hook runtime descriptor used by TML_HookEnterThunk / TML_HookLeaveThunk
struct HookRuntime;

struct HookThunkAbi {
    HookRuntime* rt = nullptr;
    std::atomic<int32_t>* inFlight = nullptr;
};
static_assert(std::is_standard_layout_v<HookThunkAbi>, "HookThunkAbi must be standard layout");
static_assert(sizeof(std::atomic<int32_t>) == 4 && std::atomic<int32_t>::is_always_lock_free,
              "std::atomic<int32_t> must be 4-byte lock-free");
#ifdef TML_X64
static_assert(offsetof(HookThunkAbi, rt) == 0x00, "HookThunkAbi x64 rt offset");
static_assert(offsetof(HookThunkAbi, inFlight) == 0x08, "HookThunkAbi x64 inFlight offset");
#else
static_assert(offsetof(HookThunkAbi, rt) == 0x00, "HookThunkAbi x86 rt offset");
static_assert(offsetof(HookThunkAbi, inFlight) == 0x04, "HookThunkAbi x86 inFlight offset");
#endif

struct HookRuntime : public std::enable_shared_from_this<HookRuntime> {
    std::atomic<bool> active{true};
    std::atomic<bool> liveEnabled{true};
    bool isCallSite = false;
    bool isTraceOnly = false;
    bool hasNativeFilter = false;
    std::string name;

    uint64_t generation = 0;
    HookThunkAbi thunkAbi{};
    std::shared_ptr<std::atomic<int32_t>> genInFlight;

    uintptr_t hookAddr = 0;
    size_t stolenLen = 0;
    uintptr_t trampolineVa = 0;   // relocated stolen instructions + jmp resume (or target of E8 for call_site)
    uintptr_t resumeVa = 0;       // hookAddr + stolenLen
    uintptr_t callTargetVa = 0;   // for call_site=true: original target of E8

    CallAbi abi = CallAbi::Auto;
    int32_t stackBytes = 0;

    CompiledExpr enabledIf;
    CompiledExpr filterExpr;
    Program onEnter;
    Program onLeave;
    uint32_t sharedLocalCount = 0;

    // Trace settings
    CompiledExpr traceCondition;
    std::string traceMessageTemplate;
    std::shared_ptr<CompiledTemplate> traceCompiledMsg;
    uint32_t traceMaxHits = 100;
    uint32_t traceThrottleMs = 0;
    uint32_t traceStackFrames = 0;
    std::atomic<uint32_t> traceHits{0};
    std::atomic<uint64_t> traceLastTickMs{0};

    VarStore* vars = nullptr;
    std::shared_ptr<const mem::SymbolTable> symbols;
};

// Allocates and installs a HookRuntime (survives in retired pool until generation drains).
bool InstallHookRuntime(const std::shared_ptr<HookRuntime>& rt, std::string& outError);
void DeactivateAllHooks();
void TryReclaimRetiredHooks(uint32_t maxWaitMs);
void ShutdownHookSystem();

// Helper for formatted `{expr:x}` / `{expr:f}` / `{0}` messages
std::string FormatInterpolated(const std::string& tmpl, ExecEnv& env, const std::vector<Value>* indexedArgs = nullptr);

} // namespace tml::vm

extern "C" {
void TML_HookEnterThunk();
void TML_HookEnterThunkEnd();
void TML_HookLeaveThunk();
#ifdef TML_X64
void DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx);
void DispatchHookLeave(tml::vm::LeaveContext* lctx);
void TML_InvokeX64(
    uintptr_t fnAddr,
    const uint64_t* gpArgs,
    const uint64_t* xmmArgs,
    uint64_t* outRax,
    uint64_t* outXmm0);
#else
void __cdecl DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx);
void __cdecl DispatchHookLeave(tml::vm::LeaveContext* lctx);
#endif
}
