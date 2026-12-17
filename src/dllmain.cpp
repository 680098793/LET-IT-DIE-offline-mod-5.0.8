// LET IT DIE overlay mod menu: dinput8.dll proxy + D3D9 EndScene hook + ImGui.
// Delivered as a proxy dinput8.dll placed next to BrgGame-Steam.exe; data lives in .\lid_mod\.
// Renderer confirmed D3D9 (BrgEngine.ini AllowD3D11=False). Toggle menu with INSERT.
//
// Threading: window messages arrive on the game's window thread, EndScene runs on UE3's render thread.
// ImGui is not thread-safe, so hkWndProc only queues messages (with modifier state captured on that thread,
// where GetKeyState is valid); they are translated into ImGui events inside EndScene. Window style changes
// (borderless) run on our own worker thread: SetWindowPos from the render thread can deadlock against the
// game thread's WM_SIZE handler, which waits for the render thread.

#include <windows.h>
#include <imm.h>
#include <windowsx.h>
#include <d3d9.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <fstream>
#include <vector>

#include "MinHook.h"
#include "imgui.h"
#include "backends/imgui_impl_dx9.h"
#include "backends/imgui_impl_win32.h"
#include "items.h"
#include "savequeue.h"
#include "overlay_rpc.h"
#include "settings.h"
#include "compat_gcc.h"
#include "ue3.h"

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "dxguid.lib")

// ---- forward decl from imgui_impl_win32 ----
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// =====================================================================
//  dinput8.dll proxy: forward the 5 exports to the real system DLL.
// =====================================================================
namespace proxy {
    HMODULE real = nullptr;
    using fnDirectInput8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    using fnDllCanUnloadNow   = HRESULT(WINAPI*)();
    using fnDllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
    using fnDllRegisterServer = HRESULT(WINAPI*)();
    using fnDllUnregisterServer = HRESULT(WINAPI*)();

    fnDirectInput8Create   pDirectInput8Create   = nullptr;
    fnDllCanUnloadNow      pDllCanUnloadNow      = nullptr;
    fnDllGetClassObject    pDllGetClassObject    = nullptr;
    fnDllRegisterServer    pDllRegisterServer    = nullptr;
    fnDllUnregisterServer  pDllUnregisterServer  = nullptr;

    void load() {
        char path[MAX_PATH];
        GetSystemDirectoryA(path, MAX_PATH);
        strcat_s(path, "\\dinput8.dll");
        real = LoadLibraryA(path);
        if (!real) return;
        pDirectInput8Create   = (fnDirectInput8Create)  GetProcAddress(real, "DirectInput8Create");
        pDllCanUnloadNow      = (fnDllCanUnloadNow)      GetProcAddress(real, "DllCanUnloadNow");
        pDllGetClassObject    = (fnDllGetClassObject)    GetProcAddress(real, "DllGetClassObject");
        pDllRegisterServer    = (fnDllRegisterServer)    GetProcAddress(real, "DllRegisterServer");
        pDllUnregisterServer  = (fnDllUnregisterServer)  GetProcAddress(real, "DllUnregisterServer");
    }
}

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u) {
    if (!proxy::pDirectInput8Create) return E_FAIL;
    return proxy::pDirectInput8Create(h, v, r, o, u);
}
extern "C" HRESULT WINAPI DllCanUnloadNow() {
    return proxy::pDllCanUnloadNow ? proxy::pDllCanUnloadNow() : S_FALSE;
}
extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID r, LPVOID* o) {
    return proxy::pDllGetClassObject ? proxy::pDllGetClassObject(c, r, o) : E_FAIL;
}
extern "C" HRESULT WINAPI DllRegisterServer() {
    return proxy::pDllRegisterServer ? proxy::pDllRegisterServer() : E_FAIL;
}
extern "C" HRESULT WINAPI DllUnregisterServer() {
    return proxy::pDllUnregisterServer ? proxy::pDllUnregisterServer() : E_FAIL;
}

// =====================================================================
//  D3D9 EndScene hook + ImGui overlay.
// =====================================================================
using EndScene_t = HRESULT(APIENTRY*)(IDirect3DDevice9*);
using Reset_t    = HRESULT(APIENTRY*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

static EndScene_t oEndScene = nullptr;
static Reset_t    oReset    = nullptr;

static bool  g_imguiInit = false;
static volatile bool g_menuOpen = false;     // written on the render thread, read by hkWndProc
static void ProcessMenuFlag() {
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 400) return;
    last = now;
    wchar_t exe[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p(exe);
    size_t s = p.find_last_of(L"\\/");
    std::wstring flag = p.substr(0, s) + L"\\lid_mod\\menu.flag";
    if (GetFileAttributesW(flag.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    char cb[8] = { 0 }; DWORD got = 0;
    HANDLE h = CreateFileW(flag.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) { ReadFile(h, cb, 7, &got, nullptr); CloseHandle(h); }
    DeleteFileW(flag.c_str());
    g_menuOpen = (got > 0 && cb[0] == '1');
}

static HWND  g_hWnd      = nullptr;
static std::mutex g_imeMu;
static std::string g_imeText;
static HIMC g_imeCtx = nullptr;
static void SetImeOpen(bool on) {
    if (!g_hWnd) return;
    if (!g_imeCtx) {
        g_imeCtx = ImmCreateContext();
        if (g_imeCtx) ImmAssociateContext(g_hWnd, g_imeCtx);
    }
    if (g_imeCtx) ImmSetOpenStatus(g_imeCtx, on ? TRUE : FALSE);
}
static WNDPROC g_oWndProc = nullptr;
static bool  g_prevInsert = false;
static ImFont* g_fontTitle = nullptr;

struct QueuedMsg { UINT msg; WPARAM w; LPARAM l; int mods; };   // mods: 1 Ctrl, 2 Shift, 4 Alt
static std::mutex g_msgMu;
static std::vector<QueuedMsg> g_msgs;

// ---- borderless window toggle (applied only on the window-ops thread, see Worker) ----
static bool     g_borderlessApplied = false;  // what is actually applied to the window
static LONG_PTR g_origStyle         = 0;
static RECT     g_origRect          = {};
static HANDLE   g_winEvent          = nullptr;
static std::atomic<int> g_wantBorderless{ -1 };

static void RequestBorderless(bool on) {
    g_wantBorderless = on ? 1 : 0;
    if (g_winEvent) SetEvent(g_winEvent);
}

static void ApplyBorderless(bool on) {
    if (!g_hWnd || on == g_borderlessApplied) return;
    if (on) {
        g_origStyle = GetWindowLongPtr(g_hWnd, GWL_STYLE);
        GetWindowRect(g_hWnd, &g_origRect);
        HMONITOR mon = MonitorFromWindow(g_hWnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfo(mon, &mi);
        SetWindowLongPtr(g_hWnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_hWnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtr(g_hWnd, GWL_STYLE, g_origStyle);
        SetWindowPos(g_hWnd, HWND_TOP, g_origRect.left, g_origRect.top,
                     g_origRect.right - g_origRect.left,
                     g_origRect.bottom - g_origRect.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    g_borderlessApplied = on;
}

// Messages FeedInput understands; only these are queued (bounded), so a hidden/minimised game that stops
// calling EndScene cannot grow the queue or replay stale clicks later.
static bool IsMenuInput(UINT msg) {
    switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_CHAR:
            return true;
    }
    return false;
}

static LRESULT CALLBACK hkWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_menuOpen) {
        // IME (Chinese/Japanese input for the search boxes): take the finished composition string and let
        // ImGui add it as UTF-8. The game must never see IME messages while the menu is open.
        if (msg == WM_IME_COMPOSITION) {
            if (lParam & GCS_RESULTSTR) {
                HIMC hc = ImmGetContext(hWnd);
                if (hc) {
                    LONG n = ImmGetCompositionStringW(hc, GCS_RESULTSTR, nullptr, 0);
                    if (n > 0) {
                        std::wstring w((size_t)n / 2, L'\0');
                        ImmGetCompositionStringW(hc, GCS_RESULTSTR, &w[0], n);
                        int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
                        if (len > 0) {
                            std::string u8((size_t)len, '\0');
                            WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &u8[0], len, nullptr, nullptr);
                            std::lock_guard<std::mutex> lk(g_imeMu);
                            g_imeText += u8;
                        }
                    }
                    ImmReleaseContext(hWnd, hc);
                }
            }
            return 0;
        }
        switch (msg) {
            case WM_IME_STARTCOMPOSITION: case WM_IME_ENDCOMPOSITION:
            case WM_IME_SETCONTEXT: case WM_IME_NOTIFY: case WM_IME_CHAR:
                return 0;
        }
        if (IsMenuInput(msg)) {
            int mods = ((GetKeyState(VK_CONTROL) & 0x8000) ? 1 : 0) | ((GetKeyState(VK_SHIFT) & 0x8000) ? 2 : 0) |
                       ((GetKeyState(VK_MENU) & 0x8000) ? 4 : 0);
            std::lock_guard<std::mutex> lk(g_msgMu);
            if (g_msgs.size() < 256) g_msgs.push_back({ msg, wParam, lParam, mods });
        }
        // Hide presses/moves from the game while the menu is open. Releases (KEYUP/BUTTONUP) still reach it, so a
        // key held when INSERT was pressed is not left stuck down after the menu closes.
        switch (msg) {
            case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
            case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
            case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
            case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
            case WM_MOUSEWHEEL:  case WM_MOUSEHWHEEL: case WM_MOUSEMOVE:
            case WM_KEYDOWN:     case WM_SYSKEYDOWN:  case WM_CHAR: case WM_SYSCHAR:
                return 0;
            case WM_INPUT:                         // raw mouse/keyboard: let Windows clean up, hide it from the game
                return DefWindowProc(hWnd, msg, wParam, lParam);
        }
    }
    return CallWindowProc(g_oWndProc, hWnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------
//  DirectInput: the game reads mouse/keyboard through dinput8 (which we proxy), not window messages, so
//  swallowing WM_* alone still lets the camera move. While the menu is open the game gets no presses/motion.
//  IDirectInputDevice8 vtable: GetDeviceState = 9, GetDeviceData = 10, GetDeviceInfo = 15 (A and W hooked).
//  Devices are classified by GetDeviceInfo (cached per device pointer), not by buffer size, so a gamepad or a
//  custom data format is never blanked (zeroed joystick axes would read as full deflection).
// ---------------------------------------------------------------------
using GDS_t = HRESULT(WINAPI*)(void*, DWORD, LPVOID);
using GDD_t = HRESULT(WINAPI*)(void*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
static GDS_t oGDS[2] = {};
static GDD_t oGDD[2] = {};
static std::string g_diStatus = "DirectInput: not hooked";
static std::atomic<long> g_cntDiOther{ 0 };
static std::atomic<long> g_cntDiState{ 0 }, g_cntDiData{ 0 }, g_cntDiBlocked{ 0 }, g_cntCursorGet{ 0 }, g_cntCursorSet{ 0 };

enum DevKind { DEV_OTHER = 0, DEV_MOUSE = 1, DEV_KEYBOARD = 2 };
static std::mutex g_devMu;
static struct { void* dev; int kind; } g_devKinds[32];
static int g_devCount = 0;

template <int I> static int KindOf(void* dev) {
    {
        std::lock_guard<std::mutex> lk(g_devMu);
        for (int i = 0; i < g_devCount; ++i) if (g_devKinds[i].dev == dev) return g_devKinds[i].kind;
    }
    DWORD type = 0;
    using GDI_t = HRESULT(WINAPI*)(void*, void*);
    GDI_t gdi = (GDI_t)(*(void***)dev)[15];
    if (I) { DIDEVICEINSTANCEW di{}; di.dwSize = sizeof di; if (SUCCEEDED(gdi(dev, &di))) type = di.dwDevType; }
    else   { DIDEVICEINSTANCEA di{}; di.dwSize = sizeof di; if (SUCCEEDED(gdi(dev, &di))) type = di.dwDevType; }
    int kind = GET_DIDEVICE_TYPE(type) == DI8DEVTYPE_MOUSE ? DEV_MOUSE
             : GET_DIDEVICE_TYPE(type) == DI8DEVTYPE_KEYBOARD ? DEV_KEYBOARD : DEV_OTHER;
    std::lock_guard<std::mutex> lk(g_devMu);
    if (g_devCount < 32) g_devKinds[g_devCount++] = { dev, kind };
    return kind;
}

template <int I> static HRESULT WINAPI hkGDS(void* self, DWORD cb, LPVOID data) {
    HRESULT hr = oGDS[I](self, cb, data);
    ++g_cntDiState;
    if (g_menuOpen && SUCCEEDED(hr) && data && KindOf<I>(self) != DEV_OTHER) { memset(data, 0, cb); ++g_cntDiBlocked; }  // = all released
    return hr;
}

// Buffered input: drop presses and motion, keep only events whose value is 0 - key/button releases (so nothing
// stays stuck down) and zero motion. Offsets can't tell axes from buttons: UE3 sets its own mouse data format,
// whose axis offsets are not the standard DIMOFS_* values (that once let mouse deltas through as "releases").
template <int I> static HRESULT WINAPI hkGDD(void* self, DWORD cbObj, LPDIDEVICEOBJECTDATA rg, LPDWORD inOut, DWORD flags) {
    HRESULT hr = oGDD[I](self, cbObj, rg, inOut, flags);    // still drains the buffer
    ++g_cntDiData;
    if (!g_menuOpen || FAILED(hr) || !inOut || !*inOut) return hr;
    int kind = KindOf<I>(self);
    if (kind == DEV_OTHER) { ++g_cntDiOther; return hr; }
    ++g_cntDiBlocked;
    if (!rg || cbObj < sizeof(DIDEVICEOBJECTDATA)) { *inOut = 0; return hr; }
    DWORD kept = 0;
    for (DWORD i = 0; i < *inOut; ++i) {
        auto* e = (LPDIDEVICEOBJECTDATA)((BYTE*)rg + (size_t)i * cbObj);
        bool release = kind == DEV_KEYBOARD ? (e->dwData & 0x80) == 0 : e->dwData == 0;
        if (release) { if (kept != i) memcpy((BYTE*)rg + (size_t)kept * cbObj, e, cbObj); ++kept; }
    }
    *inOut = kept;
    return hr;
}

// ---------------------------------------------------------------------
//  Cursor-based mouse look: UE3 viewports can turn the camera from GetCursorPos deltas and re-centre with
//  SetCursorPos, bypassing DirectInput. While the menu is open the game's SetCursorPos is ignored and its
//  GetCursorPos returns the last position the game itself set (zero delta). The overlay's own reads (ImGui
//  backend, inside EndScene) are marked with tOverlayCursor and see the real cursor.
// ---------------------------------------------------------------------
using GCP_t = BOOL(WINAPI*)(LPPOINT);
using SCP_t = BOOL(WINAPI*)(int, int);
static GCP_t oGetCursorPos = nullptr;
static SCP_t oSetCursorPos = nullptr;
static thread_local bool tOverlayCursor = false;
static std::atomic<long> g_gameCursorX{ LONG_MIN }, g_gameCursorY{ LONG_MIN };   // last game SetCursorPos
static std::atomic<long> g_openCursorX{ 0 }, g_openCursorY{ 0 };                 // cursor when the menu opened

static BOOL WINAPI hkGetCursorPos(LPPOINT p) {
    BOOL r = oGetCursorPos(p);
    if (g_menuOpen && !tOverlayCursor && r && p) {
        ++g_cntCursorGet;
        long gx = g_gameCursorX, gy = g_gameCursorY;
        if (gx != LONG_MIN) { p->x = gx; p->y = gy; } else { p->x = g_openCursorX; p->y = g_openCursorY; }
    }
    return r;
}
static BOOL WINAPI hkSetCursorPos(int x, int y) {
    if (g_menuOpen && !tOverlayCursor) { ++g_cntCursorSet; return TRUE; }   // don't yank the overlay cursor
    g_gameCursorX = x; g_gameCursorY = y;
    return oSetCursorPos(x, y);
}

static decltype(&CreateFileW) g_iatCreateFileW = nullptr;
static decltype(&CreateFileA) g_iatCreateFileA = nullptr;
static decltype(&CreateFileW) oCreateFileW = nullptr;
static decltype(&CreateFileA) oCreateFileA = nullptr;

static bool IsBootLogoFileW(const wchar_t* path) {
    if (!path) return false;
    const wchar_t* name = path;
    for (const wchar_t* q = path; *q; ++q) if (*q == L'\\' || *q == L'/') name = q + 1;
    return _wcsicmp(name, L"MV_UE.bk2") == 0 || _wcsicmp(name, L"MV_GOE.bk2") == 0 || _wcsicmp(name, L"MV_GhM.bk2") == 0;
}
static bool IsBootLogoFileA(const char* path) {
    if (!path) return false;
    const char* name = path;
    for (const char* q = path; *q; ++q) if (*q == '\\' || *q == '/') name = q + 1;
    return _stricmp(name, "MV_UE.bk2") == 0 || _stricmp(name, "MV_GOE.bk2") == 0 || _stricmp(name, "MV_GhM.bk2") == 0;
}
static std::string NarrowUtf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static HANDLE WINAPI hkCreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    if (path && (wcsstr(path, L".bk2") || wcsstr(path, L".BK2"))) {
        std::ofstream lf(NarrowUtf8(settings::ModDir()) + "\\filehook.log", std::ios::app);
        lf << GetTickCount() << " w " << NarrowUtf8(path) << "\n";
    }
    if (settings::Get().skipIntro && IsBootLogoFileW(path)) {
        std::ofstream lf(NarrowUtf8(settings::ModDir()) + "\\movie_skip.log", std::ios::app);
        lf << GetTickCount() << " skip W " << NarrowUtf8(path) << "\n";
        SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    return g_iatCreateFileW ? g_iatCreateFileW(path, access, share, sa, disp, flags, tmpl) : ::CreateFileW(path, access, share, sa, disp, flags, tmpl);
}
static HANDLE WINAPI hkCreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    if (path && (strstr(path, ".bk2") || strstr(path, ".BK2"))) {
        std::ofstream lf(NarrowUtf8(settings::ModDir()) + "\\filehook.log", std::ios::app);
        lf << GetTickCount() << " a " << path << "\n";
    }
    if (settings::Get().skipIntro && IsBootLogoFileA(path)) {
        std::ofstream lf(NarrowUtf8(settings::ModDir()) + "\\movie_skip.log", std::ios::app);
        lf << GetTickCount() << " skip A " << (path ? path : "?") << "\n";
        SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE;
    }
    return g_iatCreateFileA ? g_iatCreateFileA(path, access, share, sa, disp, flags, tmpl) : ::CreateFileA(path, access, share, sa, disp, flags, tmpl);
}
static void PatchIatForFile(HMODULE h) {
    if (!h) return;
    auto* base = (unsigned char*)h;
    auto* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!impRva) return;
    auto* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + impRva);
    for (; imp->Name; ++imp) {
        auto* thunk = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; thunk->u1.AddressOfData; ++thunk, ++iat) {
            if (thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            auto* byName = (IMAGE_IMPORT_BY_NAME*)(base + thunk->u1.AddressOfData);
            const char* name = (const char*)byName->Name;
            void** slot = (void**)&iat->u1.Function;
            void* replacement = nullptr;
            // Patch EVERY module's CreateFileA/W IAT slot, not just the first module. bink2w64.dll is statically
            // imported and opens the three boot movies (MV_UE / MV_GOE / MV_GhM) through its own CreateFileA import;
            // the old "only patch the first module" guard left Bink's slot untouched, so those three logos always played.
            if (!_stricmp(name, "CreateFileW")) {
                if (!g_iatCreateFileW && *slot != (void*)&hkCreateFileW) g_iatCreateFileW = (decltype(&CreateFileW))*slot;
                replacement = (void*)&hkCreateFileW;
            }
            else if (!_stricmp(name, "CreateFileA")) {
                if (!g_iatCreateFileA && *slot != (void*)&hkCreateFileA) g_iatCreateFileA = (decltype(&CreateFileA))*slot;
                replacement = (void*)&hkCreateFileA;
            }
            if (replacement) {
                DWORD old = 0;
                VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
                *slot = replacement;
                VirtualProtect(slot, sizeof(void*), old, &old);
            }
        }
    }
}

static void HookFile()
{
    MH_STATUS st = MH_Initialize();
    MH_STATUS r1 = MH_ERROR_NOT_INITIALIZED, r2 = MH_ERROR_NOT_INITIALIZED;
    for (const wchar_t* mod : { L"kernelbase.dll", L"kernel32.dll" }) {
        HMODULE h = GetModuleHandleW(mod);
        if (!h) continue;
        void* cw = (void*)GetProcAddress(h, "CreateFileW");
        void* ca = (void*)GetProcAddress(h, "CreateFileA");
        if (cw) { MH_STATUS r = MH_CreateHook(cw, (void*)&hkCreateFileW, (void**)&oCreateFileW); if (r == MH_OK) MH_EnableHook(cw); if (r1 == MH_ERROR_NOT_INITIALIZED) r1 = r; }
        if (ca) { MH_STATUS r = MH_CreateHook(ca, (void*)&hkCreateFileA, (void**)&oCreateFileA); if (r == MH_OK) MH_EnableHook(ca); if (r2 == MH_ERROR_NOT_INITIALIZED) r2 = r; }
    }
    std::ofstream lf(NarrowUtf8(settings::ModDir()) + "\\filehook.log", std::ios::app);
    lf << GetTickCount() << " hookfile init=" << (int)st << " w=" << (int)r1 << " a=" << (int)r2 << "\n";
}

// bink2w64.dll is imported statically today, but keep a short watcher so a delayed load still gets its
// CreateFileA IAT patched before BinkOpen is called for the boot movies.
static DWORD WINAPI BootLogoPatchThread(LPVOID) {
    for (int i = 0; i < 600; ++i) {
        HMODULE bk = GetModuleHandleW(L"bink2w64.dll");
        if (bk) { PatchIatForFile(bk); break; }
        Sleep(50);
    }
    return 0;
}

static void HookCursor() {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    void* g = u32 ? (void*)GetProcAddress(u32, "GetCursorPos") : nullptr;
    void* st = u32 ? (void*)GetProcAddress(u32, "SetCursorPos") : nullptr;
    if (g && MH_CreateHook((LPVOID)g, (LPVOID)&hkGetCursorPos, (void**)&oGetCursorPos) == MH_OK) MH_EnableHook(g);
    if (st && MH_CreateHook((LPVOID)st, (LPVOID)&hkSetCursorPos, (void**)&oSetCursorPos) == MH_OK) MH_EnableHook(st);
}

static std::string InputDiag() {
    char b[256];
    _snprintf_s(b, sizeof b, _TRUNCATE, "Input reads seen: DI state %ld, DI buffered %ld, filtered %ld, other-device %ld | cursor get blocked %ld, set blocked %ld",
                g_cntDiState.load(), g_cntDiData.load(), g_cntDiBlocked.load(), g_cntDiOther.load(), g_cntCursorGet.load(), g_cntCursorSet.load());
    return b;
}

std::string Overlay_InputDiag() { return g_diStatus + "\n" + InputDiag() + (g_menuOpen ? "\nmenu=open" : "\nmenu=closed"); }

static void HookDirectInput() {
    if (!proxy::pDirectInput8Create) { g_diStatus = "DirectInput: real dinput8 not loaded"; return; }
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return;
    // HookFile();  // MinHook early hook deadlocks - disabled
    void* hooked[4] = {};
    int nHooked = 0;
    const IID* iids[2] = { &IID_IDirectInput8A, &IID_IDirectInput8W };
    for (int w = 0; w < 2; ++w) {
        IDirectInput8W* di = nullptr;
        if (FAILED(proxy::pDirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, *iids[w], (LPVOID*)&di, nullptr)) || !di)
            continue;
        IDirectInputDevice8W* dev = nullptr;        // A/W CreateDevice share the ABI; any device gives the vtable
        if (FAILED(di->CreateDevice(GUID_SysMouse, &dev, nullptr)) || !dev) {
            dev = nullptr;
            if (FAILED(di->CreateDevice(GUID_SysKeyboard, &dev, nullptr))) dev = nullptr;
        }
        if (dev) {
            void** vt = *(void***)dev;
            void* gds = vt[9];
            void* gdd = vt[10];
            bool dupS = false, dupD = false;
            for (int i = 0; i < nHooked; ++i) { dupS |= hooked[i] == gds; dupD |= hooked[i] == gdd; }
            if (!dupS && MH_CreateHook(gds, w ? (void*)&hkGDS<1> : (void*)&hkGDS<0>, (void**)&oGDS[w]) == MH_OK &&
                MH_EnableHook(gds) == MH_OK) hooked[nHooked++] = gds;
            if (!dupD && MH_CreateHook(gdd, w ? (void*)&hkGDD<1> : (void*)&hkGDD<0>, (void**)&oGDD[w]) == MH_OK &&
                MH_EnableHook(gdd) == MH_OK) hooked[nHooked++] = gdd;
            dev->Release();
        }
        di->Release();
    }
    g_diStatus = nHooked ? "DirectInput: " + std::to_string(nHooked) + " functions hooked (mouse/keyboard blocked while menu is open)"
                         : "DirectInput: NOT hooked - game input is not blocked while the menu is open";
}

static ImGuiKey VkToKey(WPARAM vk) {
    if (vk >= 'A' && vk <= 'Z') return (ImGuiKey)(ImGuiKey_A + (int)(vk - 'A'));
    if (vk >= '0' && vk <= '9') return (ImGuiKey)(ImGuiKey_0 + (int)(vk - '0'));
    switch (vk) {
        case VK_TAB: return ImGuiKey_Tab;           case VK_RETURN: return ImGuiKey_Enter;
        case VK_ESCAPE: return ImGuiKey_Escape;     case VK_BACK: return ImGuiKey_Backspace;
        case VK_DELETE: return ImGuiKey_Delete;     case VK_SPACE: return ImGuiKey_Space;
        case VK_LEFT: return ImGuiKey_LeftArrow;    case VK_RIGHT: return ImGuiKey_RightArrow;
        case VK_UP: return ImGuiKey_UpArrow;        case VK_DOWN: return ImGuiKey_DownArrow;
        case VK_HOME: return ImGuiKey_Home;         case VK_END: return ImGuiKey_End;
        case VK_PRIOR: return ImGuiKey_PageUp;      case VK_NEXT: return ImGuiKey_PageDown;
        default: return ImGuiKey_None;
    }
}

// Translate one queued window message into ImGui input events (render thread). Mouse position is polled by
// ImGui_ImplWin32_NewFrame (GetCursorPos works from any thread), so WM_MOUSEMOVE is not needed here.
static void FeedInput(const QueuedMsg& m) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, (m.mods & 1) != 0);
    io.AddKeyEvent(ImGuiMod_Shift, (m.mods & 2) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (m.mods & 4) != 0);
    switch (m.msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: io.AddMouseButtonEvent(0, true); break;
        case WM_LBUTTONUP:   io.AddMouseButtonEvent(0, false); break;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: io.AddMouseButtonEvent(1, true); break;
        case WM_RBUTTONUP:   io.AddMouseButtonEvent(1, false); break;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: io.AddMouseButtonEvent(2, true); break;
        case WM_MBUTTONUP:   io.AddMouseButtonEvent(2, false); break;
        case WM_MOUSEWHEEL:  io.AddMouseWheelEvent(0.0f, (float)GET_WHEEL_DELTA_WPARAM(m.w) / WHEEL_DELTA); break;
        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
            ImGuiKey k = VkToKey(m.w);
            if (k != ImGuiKey_None) io.AddKeyEvent(k, m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN);
            break;
        }
        case WM_CHAR:
            if (m.w > 0 && m.w < 0x10000) io.AddInputCharacterUTF16((unsigned short)m.w);
            break;
    }
}

// Opening the menu: drop any button/key state ImGui may still think is held from before it was hidden.
static void ResetInput() {
    ImGuiIO& io = ImGui::GetIO();
    for (int b = 0; b < 3; ++b) io.AddMouseButtonEvent(b, false);
    io.ClearInputKeys();
}

// ---------------------------------------------------------------------
//  Look & feel
// ---------------------------------------------------------------------
static const ImVec4 kAccent   = ImVec4(0.80f, 0.14f, 0.16f, 1.00f);   // blood red
static const ImVec4 kYellow   = ImVec4(0.98f, 0.82f, 0.22f, 1.00f);   // LET IT DIE yellow
static const ImVec4 kGood     = ImVec4(0.45f, 0.90f, 0.50f, 1.00f);
static const ImVec4 kBad      = ImVec4(1.00f, 0.42f, 0.38f, 1.00f);
static const ImVec4 kMuted    = ImVec4(0.62f, 0.62f, 0.66f, 1.00f);

static void SetupStyle() {
    ImGuiIO& io = ImGui::GetIO();
    // Latin-1 + General Punctuation + Simplified Chinese (menu is localized).
    static const ImWchar kLatin[] = { 0x0020, 0x00FF, 0x2010, 0x2027, 0x2122, 0x2122, 0 };
    ImFontGlyphRangesBuilder rb;
    rb.AddRanges(kLatin);
    rb.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    rb.AddRanges(io.Fonts->GetGlyphRangesChineseFull());   // mushroom names and other runtime text
    static ImVector<ImWchar> ranges;
    rb.BuildRanges(&ranges);
    const char* fontPath = nullptr, *titlePath = nullptr;
    if (GetFileAttributesA("C:\\Windows\\Fonts\\msyh.ttc") != INVALID_FILE_ATTRIBUTES) {
        fontPath = "C:\\Windows\\Fonts\\msyh.ttc"; titlePath = fontPath;
    } else if (GetFileAttributesA("C:\\Windows\\Fonts\\simhei.ttf") != INVALID_FILE_ATTRIBUTES) {
        fontPath = "C:\\Windows\\Fonts\\simhei.ttf"; titlePath = fontPath;
    } else if (GetFileAttributesA("C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        fontPath = "C:\\Windows\\Fonts\\segoeui.ttf";
        titlePath = GetFileAttributesA("C:\\Windows\\Fonts\\segoeuib.ttf") != INVALID_FILE_ATTRIBUTES
                  ? "C:\\Windows\\Fonts\\segoeuib.ttf" : fontPath;
    }
    if (fontPath) {
        ImFontConfig cfg; cfg.OversampleH = 2; cfg.OversampleV = 2;
        io.Fonts->AddFontFromFileTTF(fontPath, 22.5f, &cfg, ranges.Data);
        g_fontTitle = io.Fonts->AddFontFromFileTTF(titlePath, 28.0f, &cfg, ranges.Data);
    }
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 8; s.ChildRounding = 6; s.FrameRounding = 5; s.PopupRounding = 6;
    s.GrabRounding = 4; s.TabRounding = 5; s.ScrollbarRounding = 6;
    s.WindowPadding = ImVec2(14, 12); s.FramePadding = ImVec2(9, 5); s.ItemSpacing = ImVec2(8, 7);
    s.WindowBorderSize = 1; s.FrameBorderSize = 0; s.TabBarBorderSize = 2;
    s.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]           = ImVec4(0.07f, 0.07f, 0.08f, 0.97f);
    c[ImGuiCol_ChildBg]            = ImVec4(0.10f, 0.10f, 0.11f, 1.00f);
    c[ImGuiCol_PopupBg]            = ImVec4(0.09f, 0.09f, 0.10f, 0.98f);
    c[ImGuiCol_Border]             = ImVec4(0.30f, 0.10f, 0.11f, 0.80f);
    c[ImGuiCol_Text]               = ImVec4(0.93f, 0.92f, 0.90f, 1.00f);
    c[ImGuiCol_TextDisabled]       = kMuted;
    c[ImGuiCol_TitleBg]            = ImVec4(0.12f, 0.04f, 0.05f, 1.00f);
    c[ImGuiCol_TitleBgActive]      = ImVec4(0.45f, 0.07f, 0.09f, 1.00f);
    c[ImGuiCol_TitleBgCollapsed]   = ImVec4(0.12f, 0.04f, 0.05f, 1.00f);
    c[ImGuiCol_FrameBg]            = ImVec4(0.15f, 0.15f, 0.17f, 1.00f);
    c[ImGuiCol_FrameBgHovered]     = ImVec4(0.22f, 0.16f, 0.17f, 1.00f);
    c[ImGuiCol_FrameBgActive]      = ImVec4(0.30f, 0.15f, 0.16f, 1.00f);
    c[ImGuiCol_CheckMark]          = kYellow;
    c[ImGuiCol_SliderGrab]         = kAccent;
    c[ImGuiCol_Button]             = ImVec4(0.55f, 0.10f, 0.12f, 1.00f);
    c[ImGuiCol_ButtonHovered]      = ImVec4(0.75f, 0.14f, 0.16f, 1.00f);
    c[ImGuiCol_ButtonActive]       = ImVec4(0.90f, 0.20f, 0.20f, 1.00f);
    c[ImGuiCol_Header]             = ImVec4(0.40f, 0.09f, 0.11f, 1.00f);
    c[ImGuiCol_HeaderHovered]      = ImVec4(0.58f, 0.12f, 0.14f, 1.00f);
    c[ImGuiCol_HeaderActive]       = ImVec4(0.70f, 0.15f, 0.17f, 1.00f);
    c[ImGuiCol_Separator]          = ImVec4(0.30f, 0.12f, 0.13f, 1.00f);
    c[ImGuiCol_Tab]                = ImVec4(0.16f, 0.08f, 0.09f, 1.00f);
    c[ImGuiCol_TabHovered]         = ImVec4(0.65f, 0.13f, 0.15f, 1.00f);
    c[ImGuiCol_TabSelected]        = ImVec4(0.55f, 0.10f, 0.12f, 1.00f);
    c[ImGuiCol_TabSelectedOverline]= kYellow;
    c[ImGuiCol_ScrollbarGrab]      = ImVec4(0.30f, 0.12f, 0.13f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered]=ImVec4(0.45f, 0.14f, 0.15f, 1.00f);
}

static void Hint(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

static void Heading(const char* text) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, kYellow);
    ImGui::SeparatorText(text);
    ImGui::PopStyleColor();
}

static bool CheatToggle(const char* label, const char* desc, ue3::Cheat c) {
    bool on = ue3::GetCheat(c);
    bool changed = ImGui::Checkbox(label, &on);
    if (changed) settings::SetCheat(c, on);
    ImGui::Indent(30); Hint(desc); ImGui::Unindent(30);
    return changed;
}

static ImTextureID TexId() { return (ImTextureID)(uintptr_t)items::Atlas(); }

static void DrawIcon(const items::Item& it, float size) {
    float u0, v0, u1, v1;
    if (it.icon >= 0 && items::Atlas()) {
        items::IconUV(it.icon, u0, v0, u1, v1);
        ImGui::Image(TexId(), ImVec2(size, size), ImVec2(u0, v0), ImVec2(u1, v1));
    } else {
        ImGui::Dummy(ImVec2(size, size));
    }
}

static void DrawPending() {
    auto pending = savequeue::Pending();
    Heading(pending.empty() ? "等待退出游戏：暂无" : "等待退出游戏");
    if (pending.empty()) { Hint("排队中的物品与角色升级会显示在这里。"); return; }
    for (size_t i = 0; i < pending.size(); ++i) {
        ImGui::PushID((int)i);
        if (ImGui::SmallButton("取消")) savequeue::Remove(i);
        ImGui::SameLine();
        const char* what = pending[i].op.rfind("locker", 0) == 0 ? "物品箱：" : "";
        ImGui::Text("%s%s", what, pending[i].label.c_str());
        ImGui::PopID();
    }
    Hint("退出游戏时自动应用，下次启动后可用。");
}

// ---------------------------------------------------------------------
//  Tabs
// ---------------------------------------------------------------------
static void TabCheats() {
    Heading("生存");
    CheatToggle("无限耐久", "武器与护甲永不磨损。修理仍然可用。", ue3::DURABILITY);
    CheatToggle("无限弹药", "枪械不消耗子弹。换弹与换枪不受影响。", ue3::AMMO);
    CheatToggle("无限体力", "攻击、格挡与闪避不消耗体力。", ue3::STAMINA);
    if (ue3::Faulted())
        ImGui::TextColored(kBad, "已暂停：游戏调用失败。请保存后重启游戏以重新启用。");
    else if (ue3::Unavailable())
        ImGui::TextColored(kBad, "不可用：未找到部分游戏函数（设置 > 诊断）。");
    else if (!ue3::Ready())
        ImGui::TextColored(kMuted, "正在挂载……（进入游戏世界后完成）");
    else
        ImGui::TextColored(kMuted, "%s", ue3::CheatStats().c_str());

    Heading("武器强化");
    {
        bool fbInf = settings::Get().fireBatonInf;
        if (ImGui::Checkbox("火球指挥棒：强化阶段无限（仅玩家）", &fbInf))
            settings::SetFireBatonInf(fbInf);
        ImGui::Indent(30);
        Hint("只对本地玩家生效：火球指挥棒（Fireball Baton）用强化模式进入攻击提升阶段后，"
             "冻结该阶段的计时，不进入随后的过热弱化；不会开启新强化，也不会给敌人或其它角色续时。"
             "关闭后恢复原版约 5 秒强化 → 18 秒弱化。");
        ImGui::Unindent(30);
    }

    Heading("研发");
    {
        bool rdNoConsume = settings::Get().rdNoConsume;
        if (ImGui::Checkbox("研发装备不消耗材料（阻拦扣除材料）", &rdNoConsume))
            settings::SetRdNoConsume(rdNoConsume);
        ImGui::Indent(30);
        Hint("在 Chokufunsha 研发（Part Research）装备时，拦截研发流程对玩家研发材料（ITMT_*）的扣除调用，"
             "材料数量保持不变、研发正常进行；只作用于本地玩家背包里的研发材料，不改敌人、不改武器/装备数值。"
             "关闭后恢复原版消耗。");
        ImGui::Unindent(30);
    }

    Heading("货币");
    static int amount = 100000;
    ImGui::SetNextItemWidth(170);
    if (ImGui::InputInt("##amount", &amount, 1000, 100000)) amount = (std::max)(1, (std::min)(amount, 99999999));
    static const struct { const char* label; int value; } kPresets[] = {
        { "1K", 1000 }, { "100K", 100000 }, { "1M", 1000000 }, { "10M", 10000000 } };
    for (const auto& pr : kPresets) {
        ImGui::SameLine();
        if (ImGui::SmallButton(pr.label)) amount = pr.value;
    }
    static const struct { ue3::Currency c; const char* desc; } kRows[] = {
        { ue3::CUR_KILLCOINS,  "当前角色随身携带" },
        { ue3::CUR_SPLITHIUM,  "当前角色随身携带" },
        { ue3::CUR_BANK,       "存放在 Buffalo 银行中的击杀币" },
        { ue3::CUR_TANK,       "存放在 SPLithium 储罐中的 SPLithium" },
        { ue3::CUR_BLOODNIUM,  "用于升级与血晶商店（上限 999,999）" },
        { ue3::CUR_TDM,        "东京死亡地铁点数" },
        { ue3::CUR_RECYCLE,    "回收点数（退出游戏时写入存档，重启后生效）" },
    };
    if (ImGui::BeginTable("currency", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthFixed, 165);
        ImGui::TableSetupColumn("desc", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("add", ImGuiTableColumnFlags_WidthFixed, 150);
        for (const auto& row : kRows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(ue3::CurrencyName(row.c));
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kMuted, "%s", row.desc);
            ImGui::TableNextColumn();
            ImGui::PushID((int)row.c);
            char label[48];
            bool missing = ue3::Scanned() && !ue3::CurrencyAvailable(row.c);
            snprintf(label, sizeof label, missing ? "未找到" : "+%d", amount);
            ImGui::BeginDisabled(missing);
            if (ImGui::Button(label, ImVec2(-1, 0))) ue3::QueueAddCurrency(row.c, amount);
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    Hint("直接写入游戏自身记录，因此可正常保存。每种货币均受游戏上限限制"
         "（银行与储罐上限随等级提升）；结果显示在状态栏。");

}

static void TabItems() {
    const auto& all = items::All();
    static char search[64] = "";
    static int slotFilter = 0;
    static const char* kSlots[]    = { "全部", "武器", "头部", "身体", "腿部", "研发材料", "消耗品（蘑菇）" };
    static const char* kSlotKeys[] = { "",           "Arm",     "Head", "Body", "Legs", "Material", "Consumable" };
    static int selected = -1;
    static std::vector<int> view;
    static std::string lastSearch = "\x01";
    static int lastSlot = -1;
    static size_t lastCount = 0;
    static bool showUnlisted = false, lastUnlisted = false;

    if (all.empty()) {
        ImGui::TextColored(kBad, "物品目录不可用");
        Hint(items::Error().c_str());
        Hint("需要在 dinput8.dll 旁提供 lid_mod\\items.tsv 与 lid_mod\\icons_atlas.png。");
        return;
    }
    if (!items::Error().empty()) ImGui::TextColored(kBad, "%s", items::Error().c_str());

    ImGui::SetNextItemWidth(260);
    ImGui::InputTextWithHint("##search", "按名称或部件 ID 搜索", search, sizeof search);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140);
    ImGui::Combo("##slot", &slotFilter, kSlots, IM_ARRAYSIZE(kSlots));
    ImGui::SameLine();
    ImGui::Checkbox("显示没有游戏图标的变体", &showUnlisted);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("这些部件在游戏文件中没有图标，游戏可能不会在物品箱中显示它们\n"
                          "（恶魔枪 1 就是其中之一）。");

    if (lastSearch != search || lastSlot != slotFilter || lastCount != all.size() || lastUnlisted != showUnlisted) {
        lastSearch = search; lastSlot = slotFilter; lastCount = all.size(); lastUnlisted = showUnlisted;
        std::string q(search);
        std::transform(q.begin(), q.end(), q.begin(), ::tolower);
        view.clear();
        for (int i = 0; i < (int)all.size(); ++i) {
            const auto& it = all[i];
            if (!showUnlisted && !it.gameIcon) continue;
            if (slotFilter && it.slot != kSlotKeys[slotFilter]) continue;
            if (!q.empty()) {
                std::string hay = it.name + " " + it.ptid;
                std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
                if (hay.find(q) == std::string::npos) continue;
            }
            view.push_back(i);
        }
    }
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "%d 件", (int)view.size());

    const float detailW = 250.0f;
    ImGui::BeginChild("grid", ImVec2(-detailW - 8, 0), ImGuiChildFlags_Borders);
    const float cell = 56.0f, pad = 3.0f;
    float avail = ImGui::GetContentRegionAvail().x;
    int cols = (std::max)(1, (int)((avail + 6) / (cell + pad * 2 + 6)));
    int rows = ((int)view.size() + cols - 1) / cols;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6, 6));
    ImGuiListClipper clip;
    clip.Begin(rows, cell + pad * 2 + 6);
    while (clip.Step()) {
        for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
            for (int c = 0; c < cols; ++c) {
                int vi = r * cols + c;
                if (vi >= (int)view.size()) break;
                int idx = view[vi];
                const auto& it = all[idx];
                if (c) ImGui::SameLine();
                ImGui::PushID(idx);
                bool sel = idx == selected;
                if (sel) ImGui::PushStyleColor(ImGuiCol_Button, kYellow);
                else     ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.16f, 0.18f, 1));
                bool clicked;
                if (it.icon >= 0 && items::Atlas()) {
                    float u0, v0, u1, v1; items::IconUV(it.icon, u0, v0, u1, v1);
                    clicked = ImGui::ImageButton("ic", TexId(), ImVec2(cell, cell), ImVec2(u0, v0), ImVec2(u1, v1));
                } else {
                    char tag[8] = "?";
                    if (!it.name.empty()) {
                        unsigned char c0 = (unsigned char)it.name[0];
                        int n = 1;
                        if ((c0 >> 5) == 6) n = 2; else if ((c0 >> 4) == 14) n = 3; else if ((c0 >> 3) == 30) n = 4;
                        if (n < (int)sizeof(tag) && (int)it.name.size() >= n) { memcpy(tag, it.name.data(), n); tag[n] = 0; }
                    }
                    clicked = ImGui::Button(tag, ImVec2(cell + pad * 2, cell + pad * 2));
                }
                ImGui::PopStyleColor();
                if (clicked) selected = idx;
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted(it.name.c_str());
                    ImGui::TextColored(kMuted, "%s", it.ptid.c_str());
                    if (it.reqValue > 0) ImGui::TextColored(kMuted, "需要 %s %d", it.reqStat.c_str(), it.reqValue);
                    ImGui::EndTooltip();
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::PopStyleVar(2);
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("detail", ImVec2(detailW, 0), ImGuiChildFlags_Borders);
    if (selected < 0 || selected >= (int)all.size()) {
        Hint("请在左侧选择一件物品。");
    } else {
        const auto& it = all[selected];
        DrawIcon(it, 128);
        if (g_fontTitle) ImGui::PushFont(g_fontTitle);
        ImGui::TextWrapped("%s", it.name.c_str());
        if (g_fontTitle) ImGui::PopFont();
        bool material = it.slot == "Material";
        bool consumable = it.slot == "Consumable";
        ImGui::TextColored(kMuted, "%s  -  %s", it.ptid.c_str(),
                           it.slot == "Arm" ? "武器" : material ? "研发材料" : (it.slot == "Head" ? "头部" : it.slot == "Body" ? "身体" : it.slot == "Legs" ? "腿部" : it.slot.c_str()));
        if (it.reqValue > 0) ImGui::TextColored(kYellow, "需要 %s %d", it.reqStat.c_str(), it.reqValue);
        if (!it.gameIcon)
            ImGui::TextColored(kBad, "游戏文件中没有此部件的图标——游戏可能不会在物品箱中显示它。");
        ImGui::Spacing();
        static int qty = 1;
        if (material) {
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderInt("##qty", &qty, 1, 10, "数量：%d");
            Hint("每个材料占用一个物品箱格子。");
        } else if (consumable) {
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderInt("##qty", &qty, 1, 99, "数量：%d");
            Hint("每个蘑菇占用存储箱一个格子。");
        }
        ImGui::BeginDisabled(!savequeue::Ready());
        if (consumable) {
            if (ImGui::Button("送往存储箱", ImVec2(-1, 34)))
                savequeue::Add({ "mushroom", it.ptid + "*" + std::to_string(qty), it.name });
        } else if (ImGui::Button("发送到物品箱", ImVec2(-1, 34))) {
            int n = material ? qty : 1;
            for (int i = 0; i < n; ++i) savequeue::Add({ material ? "locker_item" : "locker", it.ptid, it.name });
        }
        ImGui::EndDisabled();
        Hint(consumable ? "下次启动游戏时会出现在存储箱中（退出游戏时写入存档）。"
                        : "永久生效。下次启动游戏时会出现在物品箱中。");
        if (!material && !consumable) {
        ImGui::Spacing();
        static int hand = 0;
        if (it.slot == "Arm") { ImGui::RadioButton("右手", &hand, 0); ImGui::SameLine(); ImGui::RadioButton("左手", &hand, 1); }
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.20f, 0.23f, 1));
        if (ImGui::Button("立即试穿", ImVec2(-1, 0))) {
            std::wstring site = it.slot == "Arm" ? (hand ? L"Arm_L" : L"Arm_R") : std::wstring(it.slot.begin(), it.slot.end());
            ue3::QueuePartEquip(site, std::wstring(it.ptid.begin(), it.ptid.end()));
        }
        ImGui::PopStyleColor();
        Hint("临时预览：换下或重新加载后消失。");
        }
    }
    DrawPending();
    ImGui::EndChild();
}

static void TabFighter() {
    static int grade = 6;
    const std::string g = std::to_string(grade);

    Heading("等级（Grade）");
    Hint("游戏会按 Grade 限制角色属性上限，提高 Grade 可抬高上限。此操作本身不增加"
         "属性——之后再把属性拉满。Grade 不会被降低。");
    ImGui::SetNextItemWidth(220);
    ImGui::SliderInt("##grade", &grade, 1, 6, "等级 %d", ImGuiSliderFlags_AlwaysClamp);
    grade = (std::max)(1, (std::min)(grade, 6));          // ctrl+click types a raw value
    ImGui::SameLine();
    static const int kTypicalLevel[6] = { 33, 57, 87, 118, 149, 281 };   // exact value varies by fighter type
    ImGui::TextColored(kMuted, "上限等级约 %d", kTypicalLevel[grade - 1]);
    ImGui::BeginDisabled(!savequeue::Ready());
    if (ImGui::Button("提升当前角色", ImVec2(220, 32)))
        savequeue::Add({ "fighter_grade", "current:" + g, "Grade " + g + "：当前角色" });
    ImGui::SameLine();
    if (ImGui::Button("提升所有角色", ImVec2(220, 32)))
        savequeue::Add({ "fighter_grade", "all:" + g, "Grade " + g + "：所有角色" });
    ImGui::EndDisabled();

    Heading("属性拉满");
    Hint("把 HP、STR、DEX、VIT、STM、LUK 以及技能、背包、怒气槽按角色当前 Grade"
         "拉满，并匹配等级。退出游戏后写入存档（直接改实时经验会导致属性界面崩溃，"
         "所以采用安全方式）。");
    ImGui::BeginDisabled(!savequeue::Ready());
    if (ImGui::Button("拉满当前角色", ImVec2(220, 32)))
        savequeue::Add({ "fighter_max", "current", "属性拉满：当前角色" });
    ImGui::SameLine();
    if (ImGui::Button("拉满所有角色", ImVec2(220, 32)))
        savequeue::Add({ "fighter_max", "all", "属性拉满：所有角色" });
    ImGui::EndDisabled();
    DrawPending();
}

static void TabMush() {
    Heading("蘑菇收藏");
    if (!ue3::MushroomReady()) {
        ImGui::TextColored(kMuted, "正在从游戏读取蘑菇收藏……");
        Hint(ue3::MushroomDiag().c_str());
        return;
    }
    static std::vector<ue3::MushroomInfo> list;
    static DWORD lastRefresh = 0;
    static std::vector<std::string> applySel, infSel, enhSel;
    static bool selLoaded = false;
    DWORD now = GetTickCount();
    if (list.empty() || now - lastRefresh > 2000) {
        list = ue3::Mushrooms();
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
            const std::string& x = a.name.empty() ? a.msrid : a.name;
            const std::string& y = b.name.empty() ? b.msrid : b.name;
            return x < y;
        });
        lastRefresh = now;
    }
    if (!selLoaded) {
        applySel = ue3::MushroomApplyList();
        infSel = ue3::MushroomInfList();
        enhSel = ue3::MushroomEnhList();
        selLoaded = true;
    }
    auto has = [](const std::vector<std::string>& v, const std::string& id) {
        for (auto& s : v) if (s == id) return true;
        return false;
    };
    int collected = 0;
    for (auto& m : list) if (m.eaten || m.beaten) ++collected;
    ImGui::TextColored(kMuted, "游戏收藏进度：%d / %d    已选：附加 %d 种 / 无限 %d 种",
                       collected, (int)list.size(), (int)applySel.size(), (int)infSel.size());
    ImGui::BeginChild("mushlist", ImVec2(0, 330), ImGuiChildFlags_Borders);
    for (size_t i = 0; i < list.size(); ++i) {
        const auto& m = list[i];
        ImGui::PushID((int)i);
        bool a = has(applySel, m.msrid);
        bool f = has(infSel, m.msrid);
        bool e = has(enhSel, m.msrid);
        if (ImGui::Checkbox("##apply", &a)) {
            if (a) applySel.push_back(m.msrid);
            else applySel.erase(std::remove(applySel.begin(), applySel.end(), m.msrid), applySel.end());
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("附加：确认后立即附加，并记住，下次进游戏自动附加");
        ImGui::SameLine();
        if (ImGui::Checkbox("##inf", &f)) {
            if (f) infSel.push_back(m.msrid);
            else infSel.erase(std::remove(infSel.begin(), infSel.end(), m.msrid), infSel.end());
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("无限：仅在本菜单附加该蘑菇时把持续时间设为极大值");
        ImGui::SameLine();
        if (ImGui::Checkbox("##enh", &e)) {
            if (e) enhSel.push_back(m.msrid);
            else enhSel.erase(std::remove(enhSel.begin(), enhSel.end(), m.msrid), enhSel.end());
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("强化：附加该蘑菇“烹饪后”的强化效果（需同时勾选附加）");
        ImGui::SameLine();
        ImGui::Text("%s  %s", (m.eaten || m.beaten) ? "已集" : "未集", m.name.empty() ? m.msrid.c_str() : m.name.c_str());
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("ID: %s\n烹饪前效果: %s\n烹饪后效果: %s", m.msrid.c_str(), m.pefcid.empty() ? "（无）" : m.pefcid.c_str(), m.nefcid.empty() ? "（无）" : m.nefcid.c_str());
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (ImGui::Button("确认并保存", ImVec2(150, 32))) {
        std::string a, f, e;
        for (auto& s : applySel) { if (!a.empty()) a += ','; a += s; }
        for (auto& s : infSel)   { if (!f.empty()) f += ','; f += s; }
        for (auto& s : enhSel)   { if (!e.empty()) e += ','; e += s; }
        settings::SetMushroomSelection(a, f, e);
    }
    ImGui::SameLine();
    if (ImGui::Button("立即附加（不保存）", ImVec2(200, 32))) {
        ue3::FastApplyMush(applySel, infSel, enhSel);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("立即把勾选的蘑菇效果附加到角色，不写入 settings.ini；游戏内按 F8 可随时重新附加。");
    ImGui::SameLine();
    if (ImGui::Button("重新读取", ImVec2(110, 32))) { list.clear(); lastRefresh = 0; selLoaded = false; }
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "左框=附加，右框=无限");
    Hint("勾选“附加”的蘑菇在点“确认并保存”后立即附加，并写入 settings.ini，下次进游戏自动附加。"
         "勾选“强化”的蘑菇附加的是“烹饪后”的强化效果（如生命菇 25%→50%）；"
         "勾选“无限”的蘑菇只有在通过本菜单附加时才会把持续时间改成极大值；"
         "游戏内正常吃蘑菇不受影响（无限只作用于本菜单发起的附加）。");
    ImGui::TextWrapped("%s", ue3::MushroomDiag().c_str());
}

static std::string gStickerMsg;

static void TabStickers() {
    Heading("角色贴饰");
    struct Row { std::string id, name; bool eq; };
    static std::vector<Row> rows;
    // The game thread preloads owned stickers + localized Chinese names + final sort at startup
    // (ue3::RefreshStickerCache). The render thread only copies that finished cache: no UE3 calls,
    // no GObjects walking, no file I/O and no sorting happen when this page is opened.
    auto cache = ue3::SkillStickerCache();
    if (cache.empty()) {
        ImGui::TextColored(kMuted, ue3::SkillStickerReady()
            ? "未读取到已拥有的贴饰列表。"
            : "正在准备贴饰中文名称与排序……（后台游戏线程预加载中，请稍候）");
        if (ImGui::Button("重新读取贴饰", ImVec2(150, 0))) {
            ue3::RequestStickerRefresh();
            gStickerMsg = "已请求游戏线程重新读取贴饰名称…";
        }
        return;
    }
    rows.clear();
    rows.reserve(cache.size());
    for (auto& r : cache) rows.push_back({ r.id, r.name, r.equipped });
    static std::vector<std::string> sel;
    static std::string selInit;
    std::string cfg = settings::Get().stickerSel;
    if (cfg != selInit) {
        selInit = cfg;
        sel.clear();
        if (cfg.empty()) { for (auto& r : rows) if (r.eq) sel.push_back(r.id); }
        else {
            size_t p = 0;
            while (p <= cfg.size()) {
                size_t q = cfg.find(',', p);
                std::string part = cfg.substr(p, q == std::string::npos ? std::string::npos : q - p);
                if (!part.empty()) sel.push_back(part);
                if (q == std::string::npos) break;
                p = q + 1;
            }
            if (sel.size() > 9) sel.resize(9);   // never queue more than the game holds
        }
    }
    auto has = [&](const std::string& id) { for (auto& s : sel) if (s == id) return true; return false; };
    ImGui::TextColored(kMuted, "已拥有 %d 种贴饰（默认只列出已有；勾选后点确认，退出游戏时写入存档）", (int)rows.size());
    ImGui::SameLine();
    if (ImGui::Button("刷新列表", ImVec2(110, 0))) {
        ue3::RequestStickerRefresh();
        gStickerMsg = "已请求游戏线程后台刷新：重新读取贴饰中文名称并排序…";
    }
    ImGui::BeginChild("skllist", ImVec2(0, 310), ImGuiChildFlags_Borders);
    for (size_t i = 0; i < rows.size(); ++i) {
        bool on = has(rows[i].id);
        ImGui::PushID((int)i);
        if (ImGui::Checkbox("##on", &on)) {
            if (on) {
                if (sel.size() < 9) sel.push_back(rows[i].id);   // 9 works, 10+ crashes the client
                else { on = false; gStickerMsg = "游戏最多同时装备 9 个贴饰（10 个起会闪退）。"; }
            } else sel.erase(std::remove(sel.begin(), sel.end(), rows[i].id), sel.end());
        }
        ImGui::SameLine();
        ImGui::Text("%s", rows[i].name.empty() ? rows[i].id.c_str() : rows[i].name.c_str());
        if (!rows[i].name.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", rows[i].id.c_str());
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (ImGui::Button("确认并生效", ImVec2(150, 32))) {
        std::string joined;
        for (auto& s : sel) { if (!joined.empty()) joined += ','; joined += s; }
        settings::SetStickerSelection(joined);
        savequeue::Add({ "sticker", joined, "贴饰" });
        gStickerMsg = "贴饰已加入保存队列：退出游戏时写入存档，下次进游戏生效。";
    }
    ImGui::SameLine();
    if (ImGui::Button("清空选择", ImVec2(150, 32))) {
        sel.clear();
        settings::SetStickerSelection("");
        savequeue::Add({ "sticker", "-", "贴饰清空" });
        gStickerMsg = "已清空贴饰选择：退出游戏时写入存档。";
    }
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "已选 %d 个", (int)sel.size());
    Hint("贴饰名按游戏内语言显示；刷新会从游戏内存重读已拥有列表（新获得的贴饰会出现在这里）。");
    ImGui::Separator();
    ImGui::TextColored(kMuted, "额外附加（运行时生效，超过 9 格，不写存档）");
    static std::vector<std::string> extra;
    static std::string extraInit;
    std::string ecfg = settings::Get().stickerExtra;
    if (ecfg != extraInit) {
        extraInit = ecfg;
        extra.clear();
        size_t p0 = 0;
        while (p0 <= ecfg.size()) {
            size_t p1 = ecfg.find(',', p0);
            std::string part = ecfg.substr(p0, p1 == std::string::npos ? std::string::npos : p1 - p0);
            if (!part.empty()) extra.push_back(part);
            if (p1 == std::string::npos) break;
            p0 = p1 + 1;
        }
    }
    auto hasx = [&](const std::string& id) { for (auto& s : extra) if (s == id) return true; return false; };
    ImGui::BeginChild("sklextra", ImVec2(0, 200), ImGuiChildFlags_Borders);
    for (size_t i = 0; i < rows.size(); ++i) {
        bool onx = hasx(rows[i].id);
        ImGui::PushID(10000 + (int)i);
        if (ImGui::Checkbox("##x", &onx)) {
            if (onx) {
                if (extra.size() < 240) extra.push_back(rows[i].id);
                else { onx = false; gStickerMsg = "额外附加最多 240 个（运行时上限 256）"; }
            } else extra.erase(std::remove(extra.begin(), extra.end(), rows[i].id), extra.end());
        }
        ImGui::SameLine();
        ImGui::Text("%s", rows[i].name.empty() ? rows[i].id.c_str() : rows[i].name.c_str());
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (ImGui::Button("确认额外附加", ImVec2(150, 32))) {
        std::string joined;
        for (auto& s : extra) { if (!joined.empty()) joined += ','; joined += s; }
        settings::SetStickerExtra(joined);
        gStickerMsg = "额外附加已保存（" + std::to_string((int)extra.size()) + " 项），状态刷新后生效";
    }
    ImGui::SameLine();
    if (ImGui::Button("清空额外附加", ImVec2(150, 32))) {
        extra.clear();
        settings::SetStickerExtra("");
        gStickerMsg = "已清空额外附加";
    }
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "额外 %d 项", (int)extra.size());
    if (!gStickerMsg.empty()) ImGui::TextColored(kMuted, "%s", gStickerMsg.c_str());
}

static void TabSettings() {
    Heading("窗口");
    bool borderless = settings::Get().borderless;
    if (ImGui::Checkbox("无边框窗口", &borderless)) {
        settings::SetBorderless(borderless);
        RequestBorderless(borderless);
    }
    bool skipIntro = settings::Get().skipIntro;
    Hint("所有开关都会跨启动保留（lid_mod\\settings.ini）。");

    Heading("存档助手");
    ImGui::TextWrapped("%s", savequeue::HelperStatus().c_str());
    if (ImGui::Button("重载配置 (settings.ini)")) {
        settings::Load();
        settings::ApplyCheatsFromSettings();
        ue3::ResetSkExtraCache();
    }
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "改完配置点这里，不用重启游戏");

    if (ImGui::CollapsingHeader("诊断")) {
        ImGui::Text("FPS %.0f  |  Direct3D 9", ImGui::GetIO().Framerate);
        ImGui::TextWrapped("Bridge: %s", ue3::Status().c_str());
        ImGui::TextWrapped("%s", ue3::Diag().c_str());
        ImGui::TextWrapped("%s", g_diStatus.c_str());
        ImGui::TextWrapped("%s", InputDiag().c_str());
    }
}

static void DrawMenu() {
    static bool showResults = true;
    ImGui::SetNextWindowSize(ImVec2(1080, 900), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(700, 520), ImVec2(4000, 4000));
    ImGui::Begin("LET IT DIE  //  作弊菜单###lidmod", nullptr, ImGuiWindowFlags_NoCollapse);
    {
        static std::string sBuildInfo;
        if (sBuildInfo.empty()) {
            auto v = ue3::Mushrooms();
            char b[320];
            snprintf(b, sizeof b, "build %s %s | ue3 %s | rows %d | first [%s | %s]", __DATE__, __TIME__,
                     ue3::Ready() ? "on" : "off", (int)v.size(),
                     v.empty() ? "-" : v[0].msrid.c_str(), v.empty() ? "-" : v[0].name.c_str());
            sBuildInfo = b;
        }
        ImGui::TextColored(kMuted, "%s", sBuildInfo.c_str());
    }


    if (ue3::Faulted())
        ImGui::TextColored(kBad, "游戏调用出错，作弊功能已暂停。请先保存，再重启游戏。");

    static std::vector<std::string> results;                 // captured once the queue has loaded
    static bool haveResults = false;
    if (!haveResults && savequeue::Ready()) { results = savequeue::LastResults(); haveResults = true; }
    if (showResults && results.size() > 1) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.10f, 0.16f, 0.11f, 1));
        ImGui::BeginChild("results", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::TextColored(kGood, "上次退出后已生效（%s）：", results[0].c_str());
        for (size_t i = 1; i < results.size(); ++i) {
            const std::string& line = results[i];
            bool ok = line.rfind("OK", 0) == 0;
            const char* text = line.size() > 5 && (ok || line.rfind("FAIL", 0) == 0) ? line.c_str() + 5 : line.c_str();
            ImGui::TextColored(ok ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : kBad, "  %s", text);
        }
        if (ImGui::SmallButton("关闭")) showResults = false;
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    if (ImGui::BeginTabBar("tabs")) {
        if (ImGui::BeginTabItem("作弊"))   { TabCheats();   ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("物品"))    { TabItems();    ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("角色"))  { TabFighter();  ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("蘑菇"))   { TabMush();     ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("贴饰"))   { TabStickers(); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("设置")) { TabSettings(); ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
    ImGui::End();

    // Status strip, bottom-left of the screen, so feedback is visible from any tab.
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + 12, vp->Pos.y + vp->Size.y - 12), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("##status", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                 ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::TextColored(kMuted, "按 INSERT 隐藏菜单   |   %s", ue3::Status().c_str());
    ImGui::End();
}

static HRESULT APIENTRY hkEndScene(IDirect3DDevice9* dev) {
    ProcessMenuFlag();
    // Toggle on INSERT edge.
    bool insert = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
    bool justOpened = false;
    if (insert && !g_prevInsert) {
        if (!g_menuOpen) {
            POINT pt{};
            if (oGetCursorPos) oGetCursorPos(&pt); else GetCursorPos(&pt);
            g_openCursorX = pt.x; g_openCursorY = pt.y;          // before g_menuOpen: the game never sees (0,0)
            g_menuOpen = true; justOpened = true; SetImeOpen(true);
        } else {
            g_menuOpen = false;
            SetImeOpen(false);
            // Put the cursor back where the game left it, so its next GetCursorPos delta is zero (no camera snap).
            long gx = g_gameCursorX, gy = g_gameCursorY;
            if (oSetCursorPos) {
                if (gx != LONG_MIN) oSetCursorPos(gx, gy); else oSetCursorPos(g_openCursorX, g_openCursorY);
            }
        }
    }
    g_prevInsert = insert;
    // F8: apply the saved mushroom selection immediately (no menu, no save).
    {
        static bool prevF8 = false;
        bool f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (f8 && !prevF8 && !g_menuOpen) ue3::FastApplySaved();
        prevF8 = f8;
    }

    if (!g_imguiInit) {
        D3DDEVICE_CREATION_PARAMETERS cp{};
        dev->GetCreationParameters(&cp);
        g_hWnd = cp.hFocusWindow ? cp.hFocusWindow : GetForegroundWindow();

        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        // The game hides the OS cursor during play, and SetCursor from the render thread has no effect on the
        // game's window anyway: ImGui draws its own cursor while the menu is open and leaves the OS one alone.
        ImGui::GetIO().MouseDrawCursor = true;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        SetupStyle();
        ImGui_ImplWin32_Init(g_hWnd);
        ImGui_ImplDX9_Init(dev);
        g_oWndProc = (WNDPROC)SetWindowLongPtr(g_hWnd, GWLP_WNDPROC, (LONG_PTR)hkWndProc);
        g_imguiInit = true;
        if (settings::Get().borderless) RequestBorderless(true);
    }

    std::vector<QueuedMsg> msgs;
    { std::lock_guard<std::mutex> lk(g_msgMu); msgs.swap(g_msgs); }

    if (g_menuOpen) {
        if (justOpened) ResetInput();
        for (auto& m : msgs) FeedInput(m);
        {
            std::lock_guard<std::mutex> lk(g_imeMu);
            if (!g_imeText.empty()) { ImGui::GetIO().AddInputCharactersUTF8(g_imeText.c_str()); g_imeText.clear(); }
        }
        items::EnsureTexture(dev);
        ImGui_ImplDX9_NewFrame();
        tOverlayCursor = true;            // ImGui's own GetCursorPos must see the real cursor
        ImGui_ImplWin32_NewFrame();
        tOverlayCursor = false;
        ImGui::NewFrame();
        DrawMenu();
        ImGui::EndFrame();
        ImGui::Render();
        ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
    }
    return oEndScene(dev);
}

static HRESULT APIENTRY hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    if (g_imguiInit) ImGui_ImplDX9_InvalidateDeviceObjects();
    items::OnDeviceLost();
    HRESULT hr = oReset(dev, pp);
    if (g_imguiInit) ImGui_ImplDX9_CreateDeviceObjects();
    return hr;
}

// Build a throwaway device once to read the shared D3D9 vtable, then MinHook the real funcs. Retry-safe: the
// vtable is cached, and a hook created by an earlier attempt counts as done.
static bool InstallHooks() {
    static void* pReset = nullptr;
    static void* pEndScene = nullptr;
    if (!pEndScene) {
        IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
        if (!d3d) return false;
        // Use a real hidden top-level window for the throwaway device instead of GetDesktopWindow().
        // dgVoodoo2's D3D9 wrapper crashes inside CreateDevice when handed the desktop window
        // (d3d9.dll+0xD84CD, 0xC0000005), which made every dgVoodoo launch with this mod exit before the
        // game window appeared. A normal hidden window is accepted by both system d3d9 and dgVoodoo.
        HWND hwnd = CreateWindowExW(0, L"STATIC", L"LIDOverlayHook", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        bool ownHwnd = hwnd != nullptr;
        if (!hwnd) hwnd = GetDesktopWindow();
        D3DPRESENT_PARAMETERS pp{};
        pp.Windowed = TRUE;
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
        pp.hDeviceWindow = hwnd;
        IDirect3DDevice9* dev = nullptr;
        HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                       D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        if (FAILED(hr) || !dev) { if (ownHwnd) DestroyWindow(hwnd); d3d->Release(); return false; }
        void** vtbl = *reinterpret_cast<void***>(dev);
        pReset    = vtbl[16];
        pEndScene = vtbl[42];
        dev->Release();
        d3d->Release();
        if (ownHwnd) DestroyWindow(hwnd);
    }
    { MH_STATUS st = MH_Initialize(); if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false; }
    auto ok = [](MH_STATUS st) { return st == MH_OK || st == MH_ERROR_ALREADY_CREATED; };
    if (!ok(MH_CreateHook(pEndScene, (LPVOID)&hkEndScene, reinterpret_cast<void**>(&oEndScene)))) return false;
    if (!ok(MH_CreateHook(pReset,    (LPVOID)&hkReset,    reinterpret_cast<void**>(&oReset))))    return false;
    MH_STATUS e1 = MH_EnableHook(pEndScene), e2 = MH_EnableHook(pReset);
    return (e1 == MH_OK || e1 == MH_ERROR_ENABLED) && (e2 == MH_OK || e2 == MH_ERROR_ENABLED);
}

static std::string ModLogPath(const char* name) {
    wchar_t exe[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p(exe);
    size_t s = p.find_last_of(L"\\/");
    std::wstring dir = p.substr(0, s) + L"\\lid_mod\\";
    std::string out;
    int n = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), (int)dir.size(), nullptr, 0, nullptr, nullptr);
    out.resize(n > 0 ? n : 0);
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), (int)dir.size(), &out[0], n, nullptr, nullptr);
    return out + name;
}

DWORD WINAPI Worker(LPVOID) {
    PatchIatForFile(GetModuleHandleW(nullptr));   // block boot logos by rewriting the main module's CreateFile imports
    // Also patch bink2w64.dll (it opens MV_UE/MV_GOE/MV_GhM through its own CreateFileA import), and keep a
    // short watcher in case it is loaded after us.
    if (HMODULE bk = GetModuleHandleW(L"bink2w64.dll")) PatchIatForFile(bk);
    { HANDLE bt = CreateThread(nullptr, 0, BootLogoPatchThread, nullptr, 0, nullptr); if (bt) CloseHandle(bt); }
    settings::Load();
    Rpc_Start();                   // after Load, so an early RPC cannot save defaults over the user's ini
    items::LoadFiles();            // TSV + PNG decode here, texture upload later on the render thread
    savequeue::StartHelper();      // applies queued save edits after the game exits
    // d3d9.dll is statically imported, so it is already loaded; small wait lets the game create its device.
    for (int i = 0; i < 240; ++i) {
        { static std::vector<HMODULE> patched;
          const wchar_t* mods[] = { L"bink2w64.dll", L"ucrtbase.dll", L"msvcrt.dll", L"binkw64.dll" };
          for (const wchar_t* mn : mods) { HMODULE m = GetModuleHandleW(mn); if (!m) continue;
              bool done = false; for (HMODULE p : patched) if (p == m) done = true;
              if (!done) { PatchIatForFile(m); patched.push_back(m); } } }
        if (InstallHooks()) break;
        Sleep(500);
    }
    if (HMODULE bk = GetModuleHandleW(L"bink2w64.dll")) PatchIatForFile(bk);
    HookDirectInput();
    HookCursor();
    if (ue3::Install()) settings::ApplyCheatsFromSettings();   // BISECT: UE3 on, work off

    // Window-ops loop: style/position changes block until the game thread handles the messages, which is
    // fine here (nothing waits on this thread) but could deadlock on the render thread.
    for (;;) {
        WaitForSingleObject(g_winEvent, INFINITE);
        int want = g_wantBorderless.exchange(-1);
        if (want >= 0 && g_hWnd) ApplyBorderless(want != 0);
    }
}

// =====================================================================
static void HookFile();

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        proxy::load();
        settings::ModDir();        // initialise the shared path before any of our threads exist
        g_winEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    }
    return TRUE;
}
