#pragma once

#include "common.h"
#include "expr.h"
#include "memory.h"

namespace tml::ui {

enum class UiMemType : uint8_t {
    U8, I8, U16, I16, U32, I32, U64, I64, F32, F64, Ascii, Utf16
};

struct UiBinding {
    enum class Kind : uint8_t { None, Var, Memory };
    Kind kind = Kind::None;

    std::string varName; // lowercase without $

    UiMemType memType = UiMemType::U32;
    vm::CompiledExpr addrExpr;
    mem::SymbolTable symbols;
    size_t maxStrLen = 64;
    bool canFreeze = false;
    bool isFrozen = false;
    vm::Value frozenValue;
};

enum class UiWidgetKind : uint8_t {
    Header,
    Separator,
    SameLine,
    Spacing,
    BeginGroup,
    EndGroup,
    Label,
    Checkbox,
    SliderInt,
    SliderFloat,
    InputInt,
    InputFloat,
    InputText,
    Combo,
    FileCombo,
    Button,
    ProgressBar,
};

struct UiWidget {
    UiWidgetKind kind = UiWidgetKind::Label;
    std::string label;
    std::string tooltip;
    std::string fmt;
    double minVal = 0.0;
    double maxVal = 100.0;
    double step = 1.0;
    float barHeight = 0.0f;
    bool reloadOnChange = false;
    bool sameLineAfter = false;
    vm::CompiledExpr visibleIf;
    vm::CompiledExpr curExpr;
    vm::CompiledExpr maxExpr;
    vm::CompiledExpr colorExpr;
    mem::SymbolTable symbols;
    UiBinding binding;
    std::vector<std::string> comboOptions;
    std::vector<int64_t> comboValues;
    std::string fileDir;
    std::string fileExt;
    std::string fileNoneLabel = "Default";
    std::vector<std::string> cachedFiles;
    uint64_t cachedScanGen = 0;
    bool hasScannedFiles = false;
    vm::Program onClick;
    std::string modFileLabel;
};

struct UiTab {
    std::string title;
    std::vector<UiWidget> widgets;
};

struct HudSection {
    std::string name;
    vm::CompiledExpr visibleIf;
    vm::CompiledExpr cornerExpr;
    float alpha = 0.82f;
    float width = 290.0f;
    mem::SymbolTable symbols;
    std::vector<UiWidget> widgets;
};

struct GuiAppearance {
    float uiScale = 1.0f;
    float uiAlpha = 0.94f;
    bool popupTopmost = false;
};

void SetVarStore(vm::VarStore* vars);

void LoadGuiAppearance();
void SaveGuiAppearance();
GuiAppearance GetGuiAppearance();
void SetGuiAppearance(const GuiAppearance& app);

bool TryLoadSavedVarOverride(const std::string& modFileLabel, const std::string& varName, vm::Value& outVal);
void SaveUserVarOverride(const std::string& modFileLabel, const std::string& varName, const vm::Value& val);
void ResetAllSavedVarOverrides();

void ClearUiState();
void SetLoadedModsList(const std::vector<std::string>& mods);
void RegisterVarOrigin(const std::string& varName, const std::string& modFileLabel);
void AddUiTabSection(const std::string& tabTitle, std::vector<UiWidget> widgets);
void AddHudSection(HudSection sec);
bool HasVisibleHud();
void RenderHudOverlays();

bool ParseUiWidgetsBlock(
    const std::string& blockText,
    const mem::SymbolTable& syms,
    const std::string& modFileLabel,
    std::vector<UiWidget>& outWidgets,
    std::string& outError);

void RenderModGui(const char* backendName, bool isPopupWindow, bool* outPopupTopmostChanged = nullptr);
void TickUiFreezes();
void NotifyMenuOpened();

} // namespace tml::ui
