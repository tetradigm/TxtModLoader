#include "gui_overlay.h"
#include "logger.h"
#include "memory.h"
#include "ui_backends.h"
#include "ui_engine.h"
#include "ui_model.h"
#include "window_helper.h"

#include <d3d11.h>
#include <d3d9.h>
#include <dxgi.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace tml::gui {

namespace {

enum class ActiveBackend : int {
    None = 0,
    DX11 = 1,
    DX9 = 2,
    OpenGL = 3,
    Popup = 4,
};

std::mutex g_guiMutex;
std::mutex g_cfgMutex;
GuiConfig g_cfg{};
HANDLE g_guiThread = nullptr;
std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_menuOpen{false};
std::atomic<int> g_activeBackend{static_cast<int>(ActiveBackend::None)};
std::atomic<bool> g_loggedFirstFrame{false};
std::atomic<bool> g_uiReady{false};
std::atomic<uint64_t> g_menuOpenedAtMs{0};
std::atomic<uint64_t> g_lastWndProcToggleMs{0};
std::atomic<uint64_t> g_lastPollToggleMs{0};

// WndProc subclass state (for overlay backends)
HWND g_gameHwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
bool g_isWindowUnicode = true;

// DX11 Overlay State
using PFN_DX11Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_DX11ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_D3D11CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

struct InlineHook {
    uintptr_t targetAddr = 0;
    std::vector<uint8_t> origBytes;
    std::vector<uint8_t> patchBytes;
    bool installed = false;
};

struct RecursionDepthGuard {
    int& d;
    explicit RecursionDepthGuard(int& v) : d(v) { ++d; }
    ~RecursionDepthGuard() { --d; }
    RecursionDepthGuard(const RecursionDepthGuard&) = delete;
    RecursionDepthGuard& operator=(const RecursionDepthGuard&) = delete;
};

constexpr int kMaxHookInstallAttempts = 5;
constexpr uint64_t kHookRetryCooldownMs = 500;

InlineHook g_dx11PresentHook;
InlineHook g_dx11ResizeHook;
PFN_DX11Present g_origDx11Present = nullptr;
PFN_DX11ResizeBuffers g_origDx11ResizeBuffers = nullptr;
std::atomic<bool> g_dx11Hooked{false};
int g_dx11InstallAttempts = 0;
uint64_t g_dx11LastAttemptMs = 0;
ID3D11Device* g_dx11Device = nullptr;
ID3D11DeviceContext* g_dx11Ctx = nullptr;
ID3D11RenderTargetView* g_dx11Rtv = nullptr;
std::atomic<IDXGISwapChain*> g_dx11SwapChain{nullptr};
uikit::Dx11Backend g_dx11Ui;

// DX9 Overlay State
using PFN_Direct3DCreate9 = IDirect3D9*(WINAPI*)(UINT);
using PFN_DX9EndScene = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using PFN_DX9Present = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using PFN_DX9Reset = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

InlineHook g_dx9ResetHook;
InlineHook g_dx9PresentHook;
InlineHook g_dx9EndSceneHook;
PFN_DX9EndScene g_origDx9EndScene = nullptr;
PFN_DX9Present g_origDx9Present = nullptr;
PFN_DX9Reset g_origDx9Reset = nullptr;
std::atomic<bool> g_dx9Hooked{false};
int g_dx9InstallAttempts = 0;
uint64_t g_dx9LastAttemptMs = 0;
IDirect3DDevice9* g_dx9Device = nullptr;
HWND g_dx9Hwnd = nullptr;
bool g_dx9RenderedThisFrame = false;
uikit::Dx9Backend g_dx9Ui;

// OpenGL Overlay State
using PFN_wglSwapBuffers = BOOL(WINAPI*)(HDC);
InlineHook g_wglSwapHook;
PFN_wglSwapBuffers g_origWglSwapBuffers = nullptr;
std::atomic<bool> g_oglHooked{false};
int g_oglInstallAttempts = 0;
uint64_t g_oglLastAttemptMs = 0;
uikit::GlBackend g_glUi;

// Popup Fallback State
HWND g_popupHwnd = nullptr;
IDXGISwapChain* g_popupSwapChain = nullptr;
ID3D11Device* g_popupDevice = nullptr;
ID3D11DeviceContext* g_popupCtx = nullptr;
ID3D11RenderTargetView* g_popupRtv = nullptr;
uikit::Dx11Backend g_popupUi;

std::wstring GetSystemDllPath(const wchar_t* name) {
    wchar_t sysDir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return L"";
    std::wstring p(sysDir, len);
    if (p.back() != L'\\') p.push_back(L'\\');
    p += name;
    return p;
}

HMODULE GetSystemModuleIfLoaded(const wchar_t* name) {
    std::wstring p = GetSystemDllPath(name);
    HMODULE h = p.empty() ? nullptr : GetModuleHandleW(p.c_str());
    if (!h) h = GetModuleHandleW(name);
    return h;
}

bool SafeReadPtr(const void* addr, void* out, size_t len) {
    return mem::SafeRead(reinterpret_cast<uintptr_t>(addr), out, len);
}

template <typename FnPtr>
bool InstallInlineHook(uintptr_t targetAddr, void* detour, FnPtr& outOrig, InlineHook& hook, const char* label) {
    if (hook.installed) return true;
    if (targetAddr == 0 || !detour) return false;

    // If the target starts with a hotpatch `jmp short -5` (EB F9) and the 5-byte
    // padding slot before it already holds a JMP (E9), hook the -5 slot instead.
    uint8_t head[2] = {};
    if (targetAddr > 5 && mem::SafeRead(targetAddr, head, sizeof(head)) &&
        head[0] == 0xEB && head[1] == 0xF9) {
        uint8_t prevOp = 0;
        if (mem::SafeRead(targetAddr - 5, &prevOp, 1) && prevOp == 0xE9) {
            targetAddr -= 5;
        }
    }

    size_t stolen = 0;
    if (!mem::ComputeStolenLength(targetAddr, 5, stolen) || stolen < 5) {
        logger::LogWarn("[GUI] Inline hook LDE failed on %s at 0x%llX.",
                        label ? label : "target",
                        static_cast<unsigned long long>(targetAddr));
        return false;
    }

    constexpr size_t kCaveSize = 160;
    uint8_t* cave = mem::AllocPersistentCaveNear(targetAddr, kCaveSize);
    if (!cave) {
        logger::LogWarn("[GUI] AllocPersistentCaveNear failed on %s.", label ? label : "target");
        return false;
    }

#ifdef TML_X64
    // Place the detour pointer at cave[16..23] and trampoline at cave+32 so an
    // external overlay following E9 (1 hop) and overwriting cave[0..13] never
    // clobbers our detour pointer or trampoline.
    std::memset(cave, 0x90, 32);
    cave[0] = 0xFF;
    cave[1] = 0x25;
    uint32_t disp = 10; // next RIP is cave + 6; +10 lands at cave + 16
    std::memcpy(cave + 2, &disp, sizeof(disp));
    uintptr_t detourAddr = reinterpret_cast<uintptr_t>(detour);
    std::memcpy(cave + 16, &detourAddr, sizeof(detourAddr));
    uint8_t* tramp = cave + 32;
    constexpr size_t kTrampCap = kCaveSize - 32;
#else
    std::memset(cave, 0x90, 16);
    mem::EmitJmpAbs(cave, reinterpret_cast<uintptr_t>(detour));
    uint8_t* tramp = cave + 16;
    constexpr size_t kTrampCap = kCaveSize - 16;
#endif

    size_t written = 0;
    if (!mem::BuildRelocatedTrampoline(targetAddr, stolen, tramp, kTrampCap, written)) {
        logger::LogWarn("[GUI] BuildRelocatedTrampoline failed on %s at 0x%llX.",
                        label ? label : "target",
                        static_cast<unsigned long long>(targetAddr));
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), cave, kCaveSize);

    std::vector<uint8_t> orig(stolen);
    if (!mem::SafeRead(targetAddr, orig.data(), orig.size())) {
        return false;
    }

    std::vector<uint8_t> patch(stolen, 0x90);
    if (!mem::EmitJmpRel32(patch.data(), targetAddr, reinterpret_cast<uintptr_t>(cave))) {
        logger::LogWarn("[GUI] EmitJmpRel32 out of range for %s.", label ? label : "target");
        return false;
    }

    outOrig = reinterpret_cast<FnPtr>(tramp);
    std::atomic_thread_fence(std::memory_order_release);

    if (!mem::WritePatchBytesDirect(targetAddr, patch.data(), patch.size())) {
        outOrig = nullptr;
        logger::LogWarn("[GUI] WritePatchBytesDirect failed on %s at 0x%llX.",
                        label ? label : "target",
                        static_cast<unsigned long long>(targetAddr));
        return false;
    }

    hook.targetAddr = targetAddr;
    hook.origBytes = std::move(orig);
    hook.patchBytes = std::move(patch);
    hook.installed = true;
    return true;
}

void RemoveInlineHook(InlineHook& hook, bool forceRestore) {
    if (!hook.installed || hook.targetAddr == 0 || hook.origBytes.empty()) {
        hook.installed = false;
        return;
    }
    bool shouldRestore = forceRestore;
    if (!shouldRestore && hook.patchBytes.size() == hook.origBytes.size()) {
        std::vector<uint8_t> cur(hook.patchBytes.size());
        if (mem::SafeRead(hook.targetAddr, cur.data(), cur.size()) && cur == hook.patchBytes) {
            shouldRestore = true;
        }
    }
    if (shouldRestore) {
        mem::WritePatchBytesDirect(hook.targetAddr, hook.origBytes.data(), hook.origBytes.size());
    }
    hook.installed = false;
}

void QueryRenderDimensions(HWND hwnd, UINT bufW, UINT bufH, float& outW, float& outH) {
    if (bufW > 0 && bufH > 0) {
        outW = static_cast<float>(bufW);
        outH = static_cast<float>(bufH);
        return;
    }
    RECT rc{};
    if (hwnd && GetClientRect(hwnd, &rc)) {
        outW = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
        outH = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
        return;
    }
    outW = 1280.0f;
    outH = 720.0f;
}

bool ShouldBlockGameInput(UINT msg) {
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
        case WM_KEYDOWN: case WM_KEYUP:
        case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_CHAR: case WM_UNICHAR:
        case WM_INPUT:
            return true;
        default:
            return false;
    }
}

LRESULT CALLBACK hkOverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    static thread_local int s_depth = 0;
    struct DepthGuard {
        int& d;
        explicit DepthGuard(int& v) : d(v) { ++d; }
        ~DepthGuard() { --d; }
    } dg{s_depth};

    if (s_depth > 4) {
        return g_isWindowUnicode ? DefWindowProcW(hWnd, msg, wParam, lParam)
                                 : DefWindowProcA(hWnd, msg, wParam, lParam);
    }

    int toggleVk = VK_F10;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        toggleVk = g_cfg.toggleVk;
    }

    if (toggleVk != 0 && wParam == static_cast<WPARAM>(toggleVk)) {
        if (msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) {
            uint64_t now = GetTickCount64();
            g_lastWndProcToggleMs.store(now, std::memory_order_release);
            if ((lParam & (static_cast<LPARAM>(1) << 30)) == 0) {
                uint64_t lastPoll = g_lastPollToggleMs.load(std::memory_order_acquire);
                if (lastPoll == 0 || (now >= lastPoll && (now - lastPoll) >= 250)) {
                    ToggleMenu();
                }
            }
            return 0;
        }
        if (msg == WM_SYSKEYUP || msg == WM_KEYUP || msg == WM_SYSCHAR) {
            g_lastWndProcToggleMs.store(GetTickCount64(), std::memory_order_release);
            return 0;
        }
    }

    if (g_uiReady.load(std::memory_order_acquire) && g_menuOpen.load(std::memory_order_acquire)) {
        uikit::HandleWndProc(hWnd, msg, wParam, lParam);
        if (ShouldBlockGameInput(msg)) {
            return 0;
        }
    }

    if (g_origWndProc) {
        return g_isWindowUnicode ? CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam)
                                 : CallWindowProcA(g_origWndProc, hWnd, msg, wParam, lParam);
    }
    return g_isWindowUnicode ? DefWindowProcW(hWnd, msg, wParam, lParam)
                             : DefWindowProcA(hWnd, msg, wParam, lParam);
}

void AttachWndProc(HWND hwnd) {
    if (!hwnd || g_origWndProc) return;
    g_gameHwnd = hwnd;
    g_isWindowUnicode = (IsWindowUnicode(hwnd) != FALSE);
    g_origWndProc = reinterpret_cast<WNDPROC>(
        g_isWindowUnicode ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkOverlayWndProc))
                          : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkOverlayWndProc)));
}

void DetachWndProc() {
    if (g_gameHwnd && g_origWndProc && IsWindow(g_gameHwnd)) {
        if (g_isWindowUnicode) {
            SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        } else {
            SetWindowLongPtrA(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        }
    }
    g_origWndProc = nullptr;
    g_gameHwnd = nullptr;
}

// ============================================================================
// DX11 Overlay Implementation
// ============================================================================
void ReleaseDx11Rtv() {
    if (g_dx11Rtv) {
        g_dx11Rtv->Release();
        g_dx11Rtv = nullptr;
    }
}

void CreateDx11Rtv(IDXGISwapChain* sc) {
    ReleaseDx11Rtv();
    if (!sc || !g_dx11Device) return;
    ID3D11Texture2D* backBuf = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) && backBuf) {
        D3D11_TEXTURE2D_DESC td{};
        backBuf->GetDesc(&td);
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        const D3D11_RENDER_TARGET_VIEW_DESC* pDesc = nullptr;
        if (td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
            rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            pDesc = &rtvDesc;
        } else if (td.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) {
            rtvDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            pDesc = &rtvDesc;
        }
        g_dx11Device->CreateRenderTargetView(backBuf, pDesc, &g_dx11Rtv);
        backBuf->Release();
    }
}

void** UnwrapDxgiVTable(IDXGISwapChain* dummySc, HWND dummyWnd) {
    void** dummyVt = nullptr;
    if (!dummySc || !SafeReadPtr(dummySc, &dummyVt, sizeof(dummyVt)) || !dummyVt) return nullptr;

    void* dummyPresent = nullptr;
    SafeReadPtr(&dummyVt[8], &dummyPresent, sizeof(dummyPresent));

    HMODULE hSysDxgi = GetSystemModuleIfLoaded(L"dxgi.dll");
    HMODULE presentMod = nullptr;
    if (dummyPresent) {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(dummyPresent), &presentMod);
    }
    if (!hSysDxgi || presentMod == hSysDxgi) {
        return dummyVt;
    }

    for (size_t off = sizeof(void*); off <= 0x80; off += sizeof(void*)) {
        void* cand = nullptr;
        if (!SafeReadPtr(reinterpret_cast<const uint8_t*>(dummySc) + off, &cand, sizeof(cand))) continue;
        uintptr_t addr = reinterpret_cast<uintptr_t>(cand);
        if (!cand || addr < 0x10000 || (addr & (sizeof(void*) - 1)) != 0) continue;

        void** candVt = nullptr;
        if (!SafeReadPtr(cand, &candVt, sizeof(candVt)) || !candVt) continue;

        HMODULE vtMod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(candVt), &vtMod);
        if (vtMod != hSysDxgi) continue;

        IDXGISwapChain* qi = nullptr;
        if (SUCCEEDED(reinterpret_cast<IUnknown*>(cand)->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&qi))) && qi) {
            DXGI_SWAP_CHAIN_DESC d{};
            bool ok = SUCCEEDED(qi->GetDesc(&d)) && d.OutputWindow == dummyWnd;
            void** realVt = nullptr;
            ok = ok && SafeReadPtr(qi, &realVt, sizeof(realVt)) && realVt;
            qi->Release();
            if (ok) {
                logger::LogInfo("[GUI] Unwrapped proxy IDXGISwapChain to system dxgi.dll vtable.");
                return realVt;
            }
        }
    }
    return dummyVt;
}

HRESULT STDMETHODCALLTYPE hkDX11Present(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    static thread_local int s_depth = 0;
    RecursionDepthGuard dg{s_depth};
    if (s_depth > 8) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_acq_rel)) {
            logger::LogError("[GUI] Recursion depth exceeded in hkDX11Present; aborting loop.");
        }
        return S_OK;
    }
    if (s_depth > 1 || g_stopRequested.load(std::memory_order_acquire) ||
        !g_dx11Hooked.load(std::memory_order_acquire) || (flags & DXGI_PRESENT_TEST) != 0) {
        return g_origDx11Present(sc, syncInterval, flags);
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) || desc.OutputWindow == g_popupHwnd || !IsWindow(desc.OutputWindow)) {
        return g_origDx11Present(sc, syncInterval, flags);
    }

    int cur = g_activeBackend.load(std::memory_order_acquire);
    if (cur != static_cast<int>(ActiveBackend::None) && cur != static_cast<int>(ActiveBackend::DX11)) {
        return g_origDx11Present(sc, syncInterval, flags);
    }

    if (!g_uiReady.load(std::memory_order_acquire)) {
        ID3D11Device* dev = nullptr;
        if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) {
            return g_origDx11Present(sc, syncInterval, flags);
        }

        std::lock_guard<std::mutex> lock(g_guiMutex);
        int curLocked = g_activeBackend.load(std::memory_order_relaxed);
        if (curLocked == static_cast<int>(ActiveBackend::None) && !g_uiReady.load(std::memory_order_relaxed)) {
            ID3D11DeviceContext* ctx = nullptr;
            dev->GetImmediateContext(&ctx);
            if (ctx) {
                g_dx11Device = dev;
                g_dx11Ctx = ctx;
                g_dx11SwapChain.store(sc, std::memory_order_release);
                CreateDx11Rtv(sc);

                uikit::CreateContext();
                if (g_dx11Ui.Init(g_dx11Device, g_dx11Ctx)) {
                    AttachWndProc(desc.OutputWindow);
                    g_activeBackend.store(static_cast<int>(ActiveBackend::DX11), std::memory_order_release);
                    g_uiReady.store(true, std::memory_order_release);
                    logger::LogInfo("[GUI] Initialized DX11 in-game overlay (%ux%u).",
                                    desc.BufferDesc.Width, desc.BufferDesc.Height);
                } else {
                    uikit::DestroyContext();
                    ReleaseDx11Rtv();
                    ctx->Release();
                    dev->Release();
                    g_dx11Ctx = nullptr;
                    g_dx11Device = nullptr;
                    g_dx11SwapChain.store(nullptr, std::memory_order_release);
                }
            } else {
                dev->Release();
            }
        } else {
            dev->Release();
        }
    }

    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX11)) {
        ID3D11Device* frameDev = nullptr;
        sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&frameDev));
        bool swapChanged = (sc != g_dx11SwapChain.load(std::memory_order_acquire));
        bool devChanged = (frameDev != nullptr && frameDev != g_dx11Device);

        if (swapChanged || devChanged) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            if (g_uiReady.load(std::memory_order_relaxed) &&
                g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::DX11)) {
                if (frameDev == g_dx11Device) {
                    ReleaseDx11Rtv();
                    g_dx11SwapChain.store(sc, std::memory_order_release);
                    CreateDx11Rtv(sc);
                    if (desc.OutputWindow != g_gameHwnd) {
                        DetachWndProc();
                        AttachWndProc(desc.OutputWindow);
                    }
                    logger::LogInfo("[GUI] Rebound DX11 overlay to new swap chain (%ux%u).",
                                    desc.BufferDesc.Width, desc.BufferDesc.Height);
                } else if (frameDev != nullptr) {
                    ID3D11DeviceContext* newCtx = nullptr;
                    frameDev->GetImmediateContext(&newCtx);
                    if (newCtx) {
                        g_dx11Ui.Shutdown();
                        ReleaseDx11Rtv();
                        if (g_dx11Ctx) { g_dx11Ctx->Release(); g_dx11Ctx = nullptr; }
                        if (g_dx11Device) { g_dx11Device->Release(); g_dx11Device = nullptr; }
                        g_dx11Device = frameDev;
                        frameDev = nullptr;
                        g_dx11Ctx = newCtx;
                        g_dx11SwapChain.store(sc, std::memory_order_release);
                        CreateDx11Rtv(sc);
                        if (g_dx11Ui.Init(g_dx11Device, g_dx11Ctx)) {
                            if (desc.OutputWindow != g_gameHwnd) {
                                DetachWndProc();
                                AttachWndProc(desc.OutputWindow);
                            }
                            logger::LogInfo("[GUI] Reinitialized DX11 overlay on new device/swap chain (%ux%u).",
                                            desc.BufferDesc.Width, desc.BufferDesc.Height);
                        } else {
                            ReleaseDx11Rtv();
                            g_dx11Ctx->Release(); g_dx11Ctx = nullptr;
                            g_dx11Device->Release(); g_dx11Device = nullptr;
                            g_dx11SwapChain.store(nullptr, std::memory_order_release);
                            uikit::DestroyContext();
                            g_uiReady.store(false, std::memory_order_release);
                            g_activeBackend.store(static_cast<int>(ActiveBackend::None), std::memory_order_release);
                        }
                    }
                }
            }
        } else if (desc.OutputWindow != g_gameHwnd) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            if (desc.OutputWindow != g_gameHwnd) {
                DetachWndProc();
                AttachWndProc(desc.OutputWindow);
            }
        }

        if (frameDev) {
            frameDev->Release();
            frameDev = nullptr;
        }
    }

    const bool menuOpen = g_menuOpen.load(std::memory_order_acquire);
    const bool hudVisible = ui::HasVisibleHud();
    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX11) &&
        sc == g_dx11SwapChain.load(std::memory_order_acquire) &&
        (menuOpen || hudVisible)) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        if (!g_dx11Rtv) CreateDx11Rtv(sc);
        if (g_dx11Rtv) {
            float rw = 0.0f, rh = 0.0f;
            QueryRenderDimensions(desc.OutputWindow, desc.BufferDesc.Width, desc.BufferDesc.Height, rw, rh);
            uikit::BeginFrame(desc.OutputWindow, rw, rh, menuOpen);
            if (hudVisible) ui::RenderHudOverlays();
            if (menuOpen) ui::RenderModGui("DX11 Overlay", false);
            uikit::EndFrame();
            g_dx11Ctx->OMSetRenderTargets(1, &g_dx11Rtv, nullptr);
            g_dx11Ui.Render(uikit::GetDrawData());
            if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                logger::LogInfo("[GUI] First overlay frame rendered (DX11).");
            }
        }
    }

    return g_origDx11Present(sc, syncInterval, flags);
}

HRESULT STDMETHODCALLTYPE hkDX11ResizeBuffers(
    IDXGISwapChain* sc, UINT bufferCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    static thread_local int s_depth = 0;
    RecursionDepthGuard dg{s_depth};
    if (s_depth > 8) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_acq_rel)) {
            logger::LogError("[GUI] Recursion depth exceeded in hkDX11ResizeBuffers; aborting loop.");
        }
        return S_OK;
    }
    if (s_depth > 1 || g_stopRequested.load(std::memory_order_acquire) ||
        !g_dx11Hooked.load(std::memory_order_acquire)) {
        return g_origDx11ResizeBuffers(sc, bufferCount, w, h, fmt, flags);
    }

    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX11) &&
        sc == g_dx11SwapChain.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        ReleaseDx11Rtv();
    }
    return g_origDx11ResizeBuffers(sc, bufferCount, w, h, fmt, flags);
}

bool TryInstallDx11Hook() {
    if (g_dx11Hooked.load(std::memory_order_acquire)) return true;
    HMODULE hD3d11 = GetSystemModuleIfLoaded(L"d3d11.dll");
    if (!hD3d11) return false;

    if (g_dx11InstallAttempts >= kMaxHookInstallAttempts) return false;
    uint64_t now = GetTickCount64();
    if (g_dx11LastAttemptMs != 0 && (now - g_dx11LastAttemptMs) < kHookRetryCooldownMs) return false;
    g_dx11LastAttemptMs = now;
    ++g_dx11InstallAttempts;

    auto fnCreate = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
    if (!fnCreate) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TMLDummyDX11Wnd";
    RegisterClassExW(&wc);

    HWND dummyWnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyWnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* dummySc = nullptr;
    ID3D11Device* dummyDev = nullptr;
    ID3D11DeviceContext* dummyCtx = nullptr;
    D3D_FEATURE_LEVEL fl{};

    HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &dummySc, &dummyDev, &fl, &dummyCtx);
    if (FAILED(hr)) {
        hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &sd, &dummySc, &dummyDev, &fl, &dummyCtx);
    }

    bool ok = false;
    if (SUCCEEDED(hr) && dummySc) {
        void** vt = UnwrapDxgiVTable(dummySc, dummyWnd);
        if (vt) {
            uintptr_t presentAddr = 0;
            uintptr_t resizeAddr = 0;
            if (SafeReadPtr(&vt[8], &presentAddr, sizeof(presentAddr)) &&
                SafeReadPtr(&vt[13], &resizeAddr, sizeof(resizeAddr))) {
                ok = InstallInlineHook(presentAddr, reinterpret_cast<void*>(&hkDX11Present),
                                       g_origDx11Present, g_dx11PresentHook, "IDXGISwapChain::Present");
                if (ok) {
                    ok = InstallInlineHook(resizeAddr, reinterpret_cast<void*>(&hkDX11ResizeBuffers),
                                           g_origDx11ResizeBuffers, g_dx11ResizeHook, "IDXGISwapChain::ResizeBuffers");
                    if (!ok) {
                        RemoveInlineHook(g_dx11PresentHook, true);
                        g_origDx11Present = nullptr;
                        g_origDx11ResizeBuffers = nullptr;
                    }
                }
            }
            g_dx11Hooked.store(ok, std::memory_order_release);
        }
    }

    if (dummySc) dummySc->Release();
    if (dummyCtx) dummyCtx->Release();
    if (dummyDev) dummyDev->Release();
    DestroyWindow(dummyWnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    if (ok) {
        logger::LogInfo("[GUI] DX11 IDXGISwapChain inline hooks installed.");
    }
    return ok;
}

void UnhookDx11(bool forceRestore) {
    g_dx11Hooked.store(false, std::memory_order_release);
    RemoveInlineHook(g_dx11ResizeHook, forceRestore);
    RemoveInlineHook(g_dx11PresentHook, forceRestore);
}

// ============================================================================
// DX9 Overlay Implementation
// ============================================================================
HRESULT STDMETHODCALLTYPE hkDX9EndScene(IDirect3DDevice9* dev) {
    static thread_local int s_depth = 0;
    RecursionDepthGuard dg{s_depth};
    if (s_depth > 8) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_acq_rel)) {
            logger::LogError("[GUI] Recursion depth exceeded in hkDX9EndScene; aborting loop.");
        }
        return S_OK;
    }
    if (s_depth > 1 || g_stopRequested.load(std::memory_order_acquire) ||
        !g_dx9Hooked.load(std::memory_order_acquire)) {
        return g_origDx9EndScene(dev);
    }

    int cur = g_activeBackend.load(std::memory_order_acquire);
    if (cur != static_cast<int>(ActiveBackend::None) && cur != static_cast<int>(ActiveBackend::DX9)) {
        return g_origDx9EndScene(dev);
    }

    if (!g_dx9RenderedThisFrame) {
        // Only render onto the backbuffer (skip offscreen render-target passes)
        IDirect3DSurface9* rt = nullptr;
        IDirect3DSurface9* bb = nullptr;
        bool isBackBuffer = true;
        if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
            isBackBuffer = (rt == bb);
        }
        if (rt) rt->Release();
        if (bb) bb->Release();

        if (isBackBuffer) {
            if (!g_uiReady.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(g_guiMutex);
                if (g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::None) &&
                    !g_uiReady.load(std::memory_order_relaxed)) {
                    D3DDEVICE_CREATION_PARAMETERS cp{};
                    HWND hwnd = nullptr;
                    if (SUCCEEDED(dev->GetCreationParameters(&cp))) hwnd = cp.hFocusWindow;
                    if (!hwnd || !IsWindow(hwnd)) hwnd = window_helper::FindMainProcessWindow();
                    if (hwnd && IsWindow(hwnd)) {
                        g_dx9Device = dev;
                        g_dx9Device->AddRef();
                        g_dx9Hwnd = hwnd;

                        uikit::CreateContext();
                        if (g_dx9Ui.Init(g_dx9Device)) {
                            AttachWndProc(hwnd);
                            g_activeBackend.store(static_cast<int>(ActiveBackend::DX9), std::memory_order_release);
                            g_uiReady.store(true, std::memory_order_release);
                            logger::LogInfo("[GUI] Initialized DX9 in-game overlay.");
                        } else {
                            uikit::DestroyContext();
                            g_dx9Device->Release();
                            g_dx9Device = nullptr;
                            g_dx9Hwnd = nullptr;
                        }
                    }
                }
            }

            const bool menuOpen = g_menuOpen.load(std::memory_order_acquire);
            const bool hudVisible = ui::HasVisibleHud();
            if (g_uiReady.load(std::memory_order_acquire) &&
                g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX9) &&
                dev == g_dx9Device &&
                (menuOpen || hudVisible)) {
                std::lock_guard<std::mutex> lock(g_guiMutex);
                g_dx9RenderedThisFrame = true;
                D3DVIEWPORT9 vp{};
                UINT vw = 0, vh = 0;
                if (SUCCEEDED(dev->GetViewport(&vp)) && vp.Width > 0 && vp.Height > 0) {
                    vw = vp.Width;
                    vh = vp.Height;
                }
                float rw = 0.0f, rh = 0.0f;
                QueryRenderDimensions(g_dx9Hwnd, vw, vh, rw, rh);
                uikit::BeginFrame(g_dx9Hwnd, rw, rh, menuOpen);
                if (hudVisible) ui::RenderHudOverlays();
                if (menuOpen) ui::RenderModGui("DX9 Overlay", false);
                uikit::EndFrame();
                g_dx9Ui.Render(uikit::GetDrawData());
                if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                    logger::LogInfo("[GUI] First overlay frame rendered (DX9).");
                }
            }
        }
    }

    return g_origDx9EndScene(dev);
}

HRESULT STDMETHODCALLTYPE hkDX9Present(
    IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    static thread_local int s_depth = 0;
    RecursionDepthGuard dg{s_depth};
    if (s_depth > 8) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_acq_rel)) {
            logger::LogError("[GUI] Recursion depth exceeded in hkDX9Present; aborting loop.");
        }
        return S_OK;
    }
    if (s_depth > 1 || g_stopRequested.load(std::memory_order_acquire) ||
        !g_dx9Hooked.load(std::memory_order_acquire)) {
        return g_origDx9Present(dev, src, dst, wnd, dirty);
    }
    HRESULT hr = g_origDx9Present(dev, src, dst, wnd, dirty);
    g_dx9RenderedThisFrame = false;
    return hr;
}

HRESULT STDMETHODCALLTYPE hkDX9Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    static thread_local int s_depth = 0;
    RecursionDepthGuard dg{s_depth};
    if (s_depth > 8) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_acq_rel)) {
            logger::LogError("[GUI] Recursion depth exceeded in hkDX9Reset; aborting loop.");
        }
        return S_OK;
    }
    if (s_depth > 1 || g_stopRequested.load(std::memory_order_acquire) ||
        !g_dx9Hooked.load(std::memory_order_acquire)) {
        return g_origDx9Reset(dev, pp);
    }

    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX9) &&
        dev == g_dx9Device) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        g_dx9Ui.OnLostDevice();
    }
    HRESULT hr = g_origDx9Reset(dev, pp);
    if (SUCCEEDED(hr) && g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX9) &&
        dev == g_dx9Device) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        g_dx9Ui.OnResetDevice();
    }
    return hr;
}

bool TryInstallDx9Hook() {
    if (g_dx9Hooked.load(std::memory_order_acquire)) return true;
    HMODULE hD3d9 = GetSystemModuleIfLoaded(L"d3d9.dll");
    if (!hD3d9) return false;

    if (g_dx9InstallAttempts >= kMaxHookInstallAttempts) return false;
    uint64_t now = GetTickCount64();
    if (g_dx9LastAttemptMs != 0 && (now - g_dx9LastAttemptMs) < kHookRetryCooldownMs) return false;
    g_dx9LastAttemptMs = now;
    ++g_dx9InstallAttempts;

    auto fnCreate9 = reinterpret_cast<PFN_Direct3DCreate9>(
        reinterpret_cast<void*>(GetProcAddress(hD3d9, "Direct3DCreate9")));
    if (!fnCreate9) return false;

    IDirect3D9* d3d = fnCreate9(D3D_SDK_VERSION);
    if (!d3d) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TMLDummyDX9Wnd";
    RegisterClassExW(&wc);

    HWND dummyWnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    bool ok = false;
    if (dummyWnd) {
        D3DPRESENT_PARAMETERS pp{};
        pp.Windowed = TRUE;
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
        pp.hDeviceWindow = dummyWnd;

        IDirect3DDevice9* dev = nullptr;
        HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, dummyWnd,
                                       D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        if (FAILED(hr)) {
            hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, dummyWnd,
                                   D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        }
        if (SUCCEEDED(hr) && dev) {
            void** vt = nullptr;
            uintptr_t resetAddr = 0;
            uintptr_t presentAddr = 0;
            uintptr_t endSceneAddr = 0;
            if (SafeReadPtr(dev, &vt, sizeof(vt)) && vt &&
                SafeReadPtr(&vt[16], &resetAddr, sizeof(resetAddr)) &&
                SafeReadPtr(&vt[17], &presentAddr, sizeof(presentAddr)) &&
                SafeReadPtr(&vt[42], &endSceneAddr, sizeof(endSceneAddr))) {
                ok = InstallInlineHook(resetAddr, reinterpret_cast<void*>(&hkDX9Reset),
                                       g_origDx9Reset, g_dx9ResetHook, "IDirect3DDevice9::Reset");
                if (ok) {
                    ok = InstallInlineHook(presentAddr, reinterpret_cast<void*>(&hkDX9Present),
                                           g_origDx9Present, g_dx9PresentHook, "IDirect3DDevice9::Present");
                    if (ok) {
                        ok = InstallInlineHook(endSceneAddr, reinterpret_cast<void*>(&hkDX9EndScene),
                                               g_origDx9EndScene, g_dx9EndSceneHook, "IDirect3DDevice9::EndScene");
                        if (!ok) {
                            RemoveInlineHook(g_dx9PresentHook, true);
                            g_origDx9Present = nullptr;
                        }
                    }
                    if (!ok) {
                        RemoveInlineHook(g_dx9ResetHook, true);
                        g_origDx9Reset = nullptr;
                        g_origDx9EndScene = nullptr;
                    }
                }
                g_dx9Hooked.store(ok, std::memory_order_release);
            }
            dev->Release();
        }
        DestroyWindow(dummyWnd);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    d3d->Release();

    if (ok) {
        logger::LogInfo("[GUI] DX9 IDirect3DDevice9 inline hooks installed.");
    }
    return ok;
}

void UnhookDx9(bool forceRestore) {
    g_dx9Hooked.store(false, std::memory_order_release);
    RemoveInlineHook(g_dx9EndSceneHook, forceRestore);
    RemoveInlineHook(g_dx9PresentHook, forceRestore);
    RemoveInlineHook(g_dx9ResetHook, forceRestore);
}

// ============================================================================
// OpenGL Overlay Implementation
// ============================================================================
BOOL WINAPI hkWglSwapBuffers(HDC hdc) {
    static thread_local int s_depth = 0;
    RecursionDepthGuard dg{s_depth};
    if (s_depth > 8) {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_acq_rel)) {
            logger::LogError("[GUI] Recursion depth exceeded in hkWglSwapBuffers; aborting loop.");
        }
        return TRUE;
    }
    if (s_depth > 1 || g_stopRequested.load(std::memory_order_acquire) ||
        !g_oglHooked.load(std::memory_order_acquire)) {
        return g_origWglSwapBuffers(hdc);
    }

    int cur = g_activeBackend.load(std::memory_order_acquire);
    if (cur != static_cast<int>(ActiveBackend::None) && cur != static_cast<int>(ActiveBackend::OpenGL)) {
        return g_origWglSwapBuffers(hdc);
    }

    HWND hwnd = WindowFromDC(hdc);
    if (hwnd && IsWindow(hwnd) && hwnd != g_popupHwnd) {
        if (!g_uiReady.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            if (g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::None) &&
                !g_uiReady.load(std::memory_order_relaxed)) {
                uikit::CreateContext();
                if (g_glUi.Init()) {
                    AttachWndProc(hwnd);
                    g_activeBackend.store(static_cast<int>(ActiveBackend::OpenGL), std::memory_order_release);
                    g_uiReady.store(true, std::memory_order_release);
                    logger::LogInfo("[GUI] Initialized OpenGL in-game overlay.");
                } else {
                    uikit::DestroyContext();
                }
            }
        }

        const bool menuOpen = g_menuOpen.load(std::memory_order_acquire);
        const bool hudVisible = ui::HasVisibleHud();
        if (g_uiReady.load(std::memory_order_acquire) &&
            g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::OpenGL) &&
            (menuOpen || hudVisible)) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            float rw = 0.0f, rh = 0.0f;
            QueryRenderDimensions(hwnd, 0, 0, rw, rh);
            uikit::BeginFrame(hwnd, rw, rh, menuOpen);
            if (hudVisible) ui::RenderHudOverlays();
            if (menuOpen) ui::RenderModGui("OpenGL Overlay", false);
            uikit::EndFrame();
            g_glUi.Render(uikit::GetDrawData());
            if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                logger::LogInfo("[GUI] First overlay frame rendered (OpenGL).");
            }
        }
    }

    return g_origWglSwapBuffers(hdc);
}

bool TryInstallOpenGlHook() {
    if (g_oglHooked.load(std::memory_order_acquire)) return true;
    HMODULE hGl = GetSystemModuleIfLoaded(L"opengl32.dll");
    if (!hGl) return false;

    if (g_oglInstallAttempts >= kMaxHookInstallAttempts) return false;
    uint64_t now = GetTickCount64();
    if (g_oglLastAttemptMs != 0 && (now - g_oglLastAttemptMs) < kHookRetryCooldownMs) return false;
    g_oglLastAttemptMs = now;
    ++g_oglInstallAttempts;

    FARPROC proc = GetProcAddress(hGl, "wglSwapBuffers");
    if (!proc) return false;

    bool ok = InstallInlineHook(reinterpret_cast<uintptr_t>(proc),
                                reinterpret_cast<void*>(&hkWglSwapBuffers),
                                g_origWglSwapBuffers, g_wglSwapHook, "opengl32!wglSwapBuffers");
    g_oglHooked.store(ok, std::memory_order_release);
    if (ok) {
        logger::LogInfo("[GUI] OpenGL wglSwapBuffers hook installed.");
    }
    return ok;
}

void UnhookOpenGl(bool forceRestore) {
    g_oglHooked.store(false, std::memory_order_release);
    RemoveInlineHook(g_wglSwapHook, forceRestore);
}

// ============================================================================
// Popup Window Fallback (Win32 + DX11 Hardware/WARP)
// ============================================================================
void CleanupPopup() {
    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::Popup)) {
        g_popupUi.Shutdown();
        uikit::DestroyContext();
        g_uiReady.store(false, std::memory_order_release);
    }
    if (g_popupRtv) { g_popupRtv->Release(); g_popupRtv = nullptr; }
    if (g_popupSwapChain) { g_popupSwapChain->Release(); g_popupSwapChain = nullptr; }
    if (g_popupCtx) { g_popupCtx->Release(); g_popupCtx = nullptr; }
    if (g_popupDevice) { g_popupDevice->Release(); g_popupDevice = nullptr; }
    if (g_popupHwnd) { DestroyWindow(g_popupHwnd); g_popupHwnd = nullptr; }
}

void CreatePopupRtv() {
    if (g_popupRtv) { g_popupRtv->Release(); g_popupRtv = nullptr; }
    if (!g_popupSwapChain || !g_popupDevice) return;
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_popupSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back) {
        g_popupDevice->CreateRenderTargetView(back, nullptr, &g_popupRtv);
        back->Release();
    }
}

LRESULT CALLBACK PopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_uiReady.load(std::memory_order_acquire)) {
        uikit::HandleWndProc(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_SIZE:
            if (g_popupDevice && g_popupSwapChain && wParam != SIZE_MINIMIZED) {
                if (g_popupRtv) { g_popupRtv->Release(); g_popupRtv = nullptr; }
                g_popupSwapChain->ResizeBuffers(0, static_cast<UINT>(LOWORD(lParam)), static_cast<UINT>(HIWORD(lParam)), DXGI_FORMAT_UNKNOWN, 0);
                CreatePopupRtv();
            }
            return 0;
        case WM_CLOSE:
            g_menuOpen.store(false, std::memory_order_release);
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            int toggleVk = VK_F10;
            {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                toggleVk = g_cfg.toggleVk;
            }
            if (toggleVk != 0 && wParam == static_cast<WPARAM>(toggleVk) && (lParam & (1LL << 30)) == 0) {
                ToggleMenu();
                return 0;
            }
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool InitPopupWindow() {
    std::wstring d3dPath = GetSystemDllPath(L"d3d11.dll");
    HMODULE hD3d11 = LoadLibraryW(d3dPath.empty() ? L"d3d11.dll" : d3dPath.c_str());
    if (!hD3d11) {
        logger::LogWarn("[GUI] Popup fallback could not load d3d11.dll");
        return false;
    }
    auto fnCreate = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
    if (!fnCreate) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = PopupWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TMLPopupWndClass";
    RegisterClassExW(&wc);

    ui::GuiAppearance app = ui::GetGuiAppearance();
    DWORD exStyle = app.popupTopmost ? WS_EX_TOPMOST : 0;
    g_popupHwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"TxtModLoader Menu  [F10 to Hide]",
                                  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 740, 540,
                                  nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_popupHwnd) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g_popupHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &g_popupSwapChain, &g_popupDevice, &fl, &g_popupCtx);
    if (FAILED(hr)) {
        hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &sd, &g_popupSwapChain, &g_popupDevice, &fl, &g_popupCtx);
    }
    if (FAILED(hr) || !g_popupSwapChain || !g_popupDevice || !g_popupCtx) {
        CleanupPopup();
        return false;
    }

    CreatePopupRtv();
    uikit::CreateContext();
    if (!g_popupUi.Init(g_popupDevice, g_popupCtx)) {
        uikit::DestroyContext();
        CleanupPopup();
        return false;
    }

    g_activeBackend.store(static_cast<int>(ActiveBackend::Popup), std::memory_order_release);
    g_uiReady.store(true, std::memory_order_release);
    logger::LogInfo("[GUI] Initialized standalone Popup fallback window.");
    return true;
}

void RunPopupLoop() {
    bool wasShown = false;
    while (!g_stopRequested.load(std::memory_order_acquire)) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Poll toggle key in case game window has focus
        static bool s_wasDown = false;
        int vk = VK_F10;
        bool reqFocus = true;
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            vk = g_cfg.toggleVk;
            reqFocus = g_cfg.requireWindowFocus;
        }
        if (vk != 0) {
            bool allow = true;
            if (reqFocus) {
                HWND fg = GetForegroundWindow();
                if (fg) {
                    DWORD fgPid = 0;
                    GetWindowThreadProcessId(fg, &fgPid);
                    allow = (fgPid == GetCurrentProcessId());
                }
            }
            bool down = allow && ((GetAsyncKeyState(vk) & 0x8000) != 0);
            if (down && !s_wasDown) {
                ToggleMenu();
            }
            s_wasDown = down;
        }

        bool open = g_menuOpen.load(std::memory_order_acquire);
        if (open != wasShown) {
            ShowWindow(g_popupHwnd, open ? SW_SHOWNORMAL : SW_HIDE);
            if (open) SetForegroundWindow(g_popupHwnd);
            wasShown = open;
        }

        if (open && g_popupRtv) {
            float rw = 0.0f, rh = 0.0f;
            QueryRenderDimensions(g_popupHwnd, 0, 0, rw, rh);
            uikit::BeginFrame(g_popupHwnd, rw, rh, false);
            bool topmostChanged = false;
            ui::RenderModGui("Popup Window", true, &topmostChanged);
            if (topmostChanged) {
                ui::GuiAppearance app = ui::GetGuiAppearance();
                SetWindowPos(g_popupHwnd, app.popupTopmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                             0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            uikit::EndFrame();
            const float clearCol[4] = { 0.08f, 0.09f, 0.12f, 1.0f };
            g_popupCtx->OMSetRenderTargets(1, &g_popupRtv, nullptr);
            g_popupCtx->ClearRenderTargetView(g_popupRtv, clearCol);
            g_popupUi.Render(uikit::GetDrawData());
            g_popupSwapChain->Present(1, 0);
            if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                logger::LogInfo("[GUI] First popup frame rendered.");
            }
        } else {
            Sleep(35);
        }
    }
    CleanupPopup();
}

DWORD WINAPI GuiWorkerProc(LPVOID) {
    uint64_t startMs = GetTickCount64();
    bool s_wasDown = false;
    bool pendingPollToggle = false;
    uint64_t pendingPollSinceMs = 0;

    while (!g_stopRequested.load(std::memory_order_acquire)) {
        GuiConfig cfg;
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            cfg = g_cfg;
        }

        if (!cfg.enabled) {
            pendingPollToggle = false;
            s_wasDown = false;
            Sleep(100);
            continue;
        }

        ActiveBackend active = static_cast<ActiveBackend>(g_activeBackend.load(std::memory_order_acquire));
        uint64_t now = GetTickCount64();

        // Poll toggle key in all states (acts as fallback if WndProc misses F10 under DX11/DX9/OGL)
        if (cfg.toggleVk != 0) {
            bool allow = true;
            if (cfg.requireWindowFocus) {
                HWND fg = GetForegroundWindow();
                if (fg) {
                    DWORD fgPid = 0;
                    GetWindowThreadProcessId(fg, &fgPid);
                    allow = (fgPid == GetCurrentProcessId());
                }
            }
            bool down = allow && ((GetAsyncKeyState(cfg.toggleVk) & 0x8000) != 0);
            if (down && !s_wasDown) {
                if (active == ActiveBackend::None) {
                    g_lastPollToggleMs.store(now, std::memory_order_release);
                    ToggleMenu();
                } else {
                    pendingPollToggle = true;
                    pendingPollSinceMs = now;
                }
            }
            s_wasDown = down;

            if (pendingPollToggle && now >= pendingPollSinceMs && (now - pendingPollSinceMs >= 45)) {
                pendingPollToggle = false;
                uint64_t lastWp = g_lastWndProcToggleMs.load(std::memory_order_acquire);
                if (lastWp == 0 || (lastWp + 50 < pendingPollSinceMs)) {
                    g_lastPollToggleMs.store(now, std::memory_order_release);
                    ToggleMenu();
                }
            }
        } else {
            pendingPollToggle = false;
            s_wasDown = false;
        }

        if (active == ActiveBackend::None) {
            // Try installing requested / auto overlay hooks as game loads graphics DLLs
            if (cfg.backend == BackendPref::Auto || cfg.backend == BackendPref::DX11) {
                TryInstallDx11Hook();
            }
            if (cfg.backend == BackendPref::Auto || cfg.backend == BackendPref::DX9) {
                TryInstallDx9Hook();
            }
            if (cfg.backend == BackendPref::Auto || cfg.backend == BackendPref::OpenGL) {
                TryInstallOpenGlHook();
            }

            // Check popup fallback trigger
            bool wantPopup = (cfg.backend == BackendPref::Popup);
            if (!wantPopup && cfg.backend == BackendPref::Auto) {
                bool anyApiHooked = g_dx11Hooked.load(std::memory_order_acquire) ||
                                    g_dx9Hooked.load(std::memory_order_acquire) ||
                                    g_oglHooked.load(std::memory_order_acquire);
                bool open = g_menuOpen.load(std::memory_order_acquire);
                uint64_t openAt = g_menuOpenedAtMs.load(std::memory_order_acquire);
                if (!anyApiHooked && (now - startMs >= 1500) && open) {
                    wantPopup = true;
                } else if (anyApiHooked && open && openAt != 0 && (now - openAt >= 1200)) {
                    wantPopup = true;
                }
            }

            if (wantPopup) {
                std::lock_guard<std::mutex> lock(g_guiMutex);
                if (g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::None)) {
                    UnhookDx11(false);
                    UnhookDx9(false);
                    UnhookOpenGl(false);
                    if (InitPopupWindow()) {
                        RunPopupLoop();
                        return 0;
                    }
                }
            }
        }

        Sleep(active == ActiveBackend::None ? 50 : 25);
    }
    return 0;
}

} // namespace

void Start(const GuiConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_cfg = cfg;
    }
    if (cfg.showOnStartup) {
        g_menuOpen.store(true, std::memory_order_release);
        g_menuOpenedAtMs.store(GetTickCount64(), std::memory_order_release);
        ui::NotifyMenuOpened();
    }
    ui::LoadGuiAppearance();
    if (!g_guiThread && cfg.enabled) {
        g_stopRequested.store(false, std::memory_order_release);
        g_guiThread = CreateThread(nullptr, 0, GuiWorkerProc, nullptr, 0, nullptr);
    }
}

void Reconfigure(const GuiConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_cfg = cfg;
    }
    if (!g_guiThread && cfg.enabled && !g_stopRequested.load(std::memory_order_acquire)) {
        g_guiThread = CreateThread(nullptr, 0, GuiWorkerProc, nullptr, 0, nullptr);
    }
}

void Shutdown() {
    g_stopRequested.store(true, std::memory_order_release);
    if (g_guiThread) {
        WaitForSingleObject(g_guiThread, 1500);
        CloseHandle(g_guiThread);
        g_guiThread = nullptr;
    }

    std::lock_guard<std::mutex> lock(g_guiMutex);
    UnhookDx11(true);
    UnhookDx9(true);
    UnhookOpenGl(true);
    DetachWndProc();
    g_dx11InstallAttempts = 0;
    g_dx11LastAttemptMs = 0;
    g_dx9InstallAttempts = 0;
    g_dx9LastAttemptMs = 0;
    g_oglInstallAttempts = 0;
    g_oglLastAttemptMs = 0;

    ActiveBackend b = static_cast<ActiveBackend>(g_activeBackend.load(std::memory_order_relaxed));
    if (g_uiReady.load(std::memory_order_relaxed)) {
        if (b == ActiveBackend::DX11) g_dx11Ui.Shutdown();
        else if (b == ActiveBackend::DX9) g_dx9Ui.Shutdown();
        else if (b == ActiveBackend::OpenGL) g_glUi.Shutdown();
        else if (b == ActiveBackend::Popup) g_popupUi.Shutdown();
        uikit::DestroyContext();
        g_uiReady.store(false, std::memory_order_relaxed);
    }

    ReleaseDx11Rtv();
    if (g_dx11Ctx) { g_dx11Ctx->Release(); g_dx11Ctx = nullptr; }
    if (g_dx11Device) { g_dx11Device->Release(); g_dx11Device = nullptr; }
    g_dx11SwapChain.store(nullptr, std::memory_order_release);
    g_lastWndProcToggleMs.store(0, std::memory_order_release);
    g_lastPollToggleMs.store(0, std::memory_order_release);

    if (g_dx9Device) { g_dx9Device->Release(); g_dx9Device = nullptr; }
    g_dx9Hwnd = nullptr;
    g_activeBackend.store(static_cast<int>(ActiveBackend::None), std::memory_order_release);
}

bool ToggleMenu() {
    bool next = !g_menuOpen.load(std::memory_order_acquire);
    SetMenuOpen(next);
    return next;
}

bool IsMenuOpen() {
    return g_menuOpen.load(std::memory_order_acquire);
}

void SetMenuOpen(bool open) {
    bool prev = g_menuOpen.exchange(open, std::memory_order_acq_rel);
    if (open) {
        g_menuOpenedAtMs.store(GetTickCount64(), std::memory_order_release);
        if (!prev) {
            ui::NotifyMenuOpened();
        }
    }
}

const char* GetActiveBackendName() {
    switch (static_cast<ActiveBackend>(g_activeBackend.load(std::memory_order_acquire))) {
        case ActiveBackend::DX11: return "DX11 Overlay";
        case ActiveBackend::DX9: return "DX9 Overlay";
        case ActiveBackend::OpenGL: return "OpenGL Overlay";
        case ActiveBackend::Popup: return "Popup Window";
        default: return "Pending";
    }
}

} // namespace tml::gui
