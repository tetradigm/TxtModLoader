#pragma once

#include "common.h"

#include <atomic>
#include <functional>
#include <unordered_map>

namespace tml::mem {

struct AobByte {
    uint8_t value = 0;
    uint8_t mask = 0; // 0xFF exact, 0x00 wildcard, 0xF0/0x0F nibble wildcard
};

struct DecodedInstr {
    uint8_t length = 0;
    uint8_t opcode = 0;
    uint8_t opcode2 = 0;
    bool hasModRM = false;
    uint8_t modrmOffset = 0;
    uint8_t modrm = 0;
    bool isRipRelative = false;
    uint8_t dispOffset = 0;
    uint8_t dispSize = 0;
    bool isRelBranch = false;
    uint8_t relOffset = 0;
    uint8_t relSize = 0; // 1 or 4
    bool isCall = false;
    bool isJmp = false;
    bool isJcc = false;
    uint8_t jccCode = 0; // 0x0..0xF
};

struct PatchRecord {
    uintptr_t addr = 0;
    std::vector<uint8_t> origBytes;
    std::string label;
};

struct AddressRange {
    uintptr_t start = 0;
    uintptr_t end = 0; // exclusive
};

struct SymbolTable {
    uintptr_t exeBase = 0;
    uintptr_t canonicalImageBase = 0;
    std::unordered_map<std::string, uintptr_t> symbols; // lowercase name -> addr
};

void Init();
uintptr_t GetExeBase();
uintptr_t GetDefaultCanonicalBase();
uintptr_t RebaseVa(uintptr_t canonicalVa, uintptr_t canonicalBase);

bool IsReadable(uintptr_t addr, size_t len);
bool SafeRead(uintptr_t addr, void* outBuf, size_t len);
bool SafeWrite(uintptr_t addr, const void* data, size_t len);
bool FastRead(uintptr_t addr, void* outBuf, size_t len);
bool FastWrite(uintptr_t addr, const void* data, size_t len);

bool ParseAobPattern(const std::string& patternStr, std::vector<AobByte>& outPattern);
bool MatchAobAt(uintptr_t addr, const std::vector<AobByte>& pattern);
std::string FormatBytesHex(const uint8_t* data, size_t len);
void LogByteMismatch(const char* label, uintptr_t addr, const std::vector<AobByte>& expected);

bool IsModuleLoaded(const std::string& modName);
bool GetModuleRange(const std::string& modName, uintptr_t& outBase, size_t& outSize);
bool GetModuleSectionRange(const std::string& modName, const std::string& secName, uintptr_t& outBase, size_t& outSize);
void ExtractReferencedModules(
    const std::string& expr,
    std::vector<std::string>& outModules,
    std::vector<std::string>& outSymRefs);

uintptr_t ScanAobInRange(uintptr_t start, size_t size, const std::vector<AobByte>& pattern, size_t occurrence = 1);
uintptr_t ScanAob(
    const std::string& patternStr,
    const std::string& moduleName = "exe",
    const std::string& sectionName = "",
    size_t occurrence = 1);

bool DecodeInstruction(const uint8_t* code, bool is64, DecodedInstr& out);
bool ComputeStolenLength(uintptr_t addr, size_t minBytes, size_t& outStolenLen);

uint8_t* AllocCaveNear(uintptr_t target, size_t size);
uint8_t* AllocPersistentCaveNear(uintptr_t target, size_t size);
uint8_t* AllocDataNear(uintptr_t target, size_t size);
uint64_t GetCurrentCaveGeneration();
uint64_t AdvanceCaveGeneration();
std::vector<AddressRange> GetCaveRangesForGeneration(uint64_t gen);
void ReclaimCaveGeneration(uint64_t gen);
size_t GetCommittedModCaveBytes();
bool AreAnyThreadsInRanges(
    const std::vector<AddressRange>& ranges,
    const std::atomic<int32_t>* inFlightCounter = nullptr);
void EmitJmpAbs(uint8_t* buf, uintptr_t target);
bool EmitJmpRel32(uint8_t* buf, uintptr_t fromVa, uintptr_t toVa);

// Relocates `stolenLen` bytes from `srcAddr` as if placed at `dstVa`.
bool RelocateStolenInstructions(
    uintptr_t srcAddr,
    size_t stolenLen,
    uintptr_t dstVa,
    std::vector<uint8_t>& outBytes);

// Relocates `stolenLen` bytes from `srcAddr` into `caveBuf` and appends a jump to `srcAddr + stolenLen`.
bool BuildRelocatedTrampoline(
    uintptr_t srcAddr,
    size_t stolenLen,
    uint8_t* caveBuf,
    size_t caveCap,
    size_t& outWritten);

// Reversible patch ledger
bool ApplyPatchBytes(uintptr_t addr, const uint8_t* data, size_t len, const std::string& label);
bool ApplyPatchNops(uintptr_t addr, size_t len, const std::string& label);
bool PatchJumpToCave(uintptr_t addr, size_t stolenLen, uintptr_t caveTarget, const std::string& label);
void BeginPatchBatch();
bool CommitPatchBatch();
bool WritePatchBytesDirect(uintptr_t addr, const uint8_t* data, size_t len);
bool RecordPatchOriginal(uintptr_t addr, size_t len, const std::string& label);
void RevertAllPatches();
size_t GetActivePatchCount();

void SetSpecialSymbolResolver(std::function<uintptr_t(const std::string&)> fn);

// Address expression resolver (va(...), exe+0x..., "mod.dll"+0x..., export(...), @sym, aob(...))
bool ResolveAddressExpression(
    const std::string& expr,
    const SymbolTable& syms,
    uintptr_t& outAddr,
    std::string& outError);

} // namespace tml::mem
