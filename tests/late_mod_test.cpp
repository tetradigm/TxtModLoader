#include <cstdint>
#include <windows.h>

extern "C" {

__declspec(dllexport) volatile uint32_t g_lateData = 0x11223344u;

__declspec(dllexport) __declspec(noinline) int32_t __cdecl Late_AddOne(int32_t x) {
    return x + 1;
}

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Late_PatchVal() {
    return g_lateData;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) {
    return TRUE;
}
