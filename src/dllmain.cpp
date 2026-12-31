// Styx Engine Fix - standalone fixes for Styx: Master of Shadows (UE3, 64-bit), loaded as dinput8.dll.
//
// 1. Physics at high frame rates: UE3 steps PhysX once per frame with the frame time. PhysX pushes
//    interpenetrating bodies apart with a velocity of roughly depth / step, so at 360 fps a freshly started
//    ragdoll is pushed ~6x harder than at the 62 fps the game was tuned for and flies away. We hook
//    NpScene::setTiming and raise the step to at least 1/PhysicsRate; PhysX then accumulates frame times
//    and simulates in those fixed steps, independent of the frame rate.
// 2. Frame rate limit: the game caps itself at 62 fps ([Engine.Engine] MaxSmoothedFrameRate). Before the
//    engine reads its config we write the limit chosen in StyxEngineFix.ini into the user's StyxEngine.ini.
//
// 3. Borderless fullscreen ([Display] Borderless=1): the game is started windowed and its window gets no
//    title bar or border and covers the monitor. Needed for frame generation (OptiScaler), which cannot
//    present in exclusive fullscreen. Lives here rather than in the ReShade add-on because ReShade loads and
//    unloads add-ons while the game starts, and these hooks must stay valid for the whole process.
//
// Every other DirectInput call is forwarded to the system dinput8.dll.

#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstdarg>
#include <string>

// ---------------------------------------------------------------- log

static std::wstring g_dir;  // game exe folder, with trailing backslash

static void Log(const char* fmt, ...)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, (g_dir + L"StyxEngineFix.log").c_str(), L"a") != 0 || !f)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%02u:%02u:%02u ", t.wHour, t.wMinute, t.wSecond);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

// ---------------------------------------------------------------- settings

static int g_fpsLimit = 144;     // 0 = unlimited
static int g_physicsRate = 62;   // Hz; 0 = off (the game is tuned for its own 62 fps cap)
static bool g_borderless = false;

static void LoadSettings()
{
    const std::wstring ini = g_dir + L"StyxEngineFix.ini";
    g_fpsLimit = GetPrivateProfileIntW(L"Framerate", L"FpsLimit", 144, ini.c_str());
    g_physicsRate = GetPrivateProfileIntW(L"Physics", L"PhysicsRate", 62, ini.c_str());
    g_borderless = GetPrivateProfileIntW(L"Display", L"Borderless", 0, ini.c_str()) != 0;
    if (g_fpsLimit < 0)
        g_fpsLimit = 0;
    if (g_physicsRate < 0)
        g_physicsRate = 0;
}

// ---------------------------------------------------------------- frame rate limit

// %USERPROFILE%\Documents (or its redirected location, e.g. OneDrive) from the registry: shell32 must not
// be used while the loader lock is held.
static std::wstring DocumentsFolder()
{
    wchar_t raw[MAX_PATH] = {}, expanded[MAX_PATH] = {};
    DWORD size = sizeof(raw);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
                     L"Personal", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, raw, &size) != ERROR_SUCCESS)
        return L"";
    ExpandEnvironmentStringsW(raw, expanded, MAX_PATH);
    return expanded;
}

static void ApplyFpsLimit()
{
    const std::wstring ini = DocumentsFolder() + L"\\My Games\\Styx\\StyxGame\\Config\\StyxEngine.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log("frame rate: %ls not found (first start?), limit applies from the next start", ini.c_str());
        return;
    }
    const int limit = g_fpsLimit > 0 ? g_fpsLimit : 1000;  // the engine needs a number; 1000 = effectively none
    wchar_t value[16];
    swprintf_s(value, L"%d", limit);
    WritePrivateProfileStringW(L"Engine.Engine", L"bSmoothFrameRate", L"TRUE", ini.c_str());
    WritePrivateProfileStringW(L"Engine.Engine", L"MaxSmoothedFrameRate", value, ini.c_str());
    Log("frame rate: limit %s%d fps written to StyxEngine.ini", g_fpsLimit > 0 ? "" : "unlimited, ", limit);
}

// ---------------------------------------------------------------- borderless window
// The game must run windowed: its Fullscreen choice is kept in two places (the menu's StyxSettings.ini and
// the engine's StyxSystemSettings.ini, which the game rewrites from the first), so both are set to windowed
// before the engine reads them. Then the game's own window calls are hooked in StyxGame.exe's import table:
// AdjustWindowRect(Ex) adds no frame, SetWindowLong(Ptr) drops the frame styles of top-level windows, and
// the desktop work area is the whole monitor (the game would otherwise shrink the window to fit above the
// taskbar). The game then creates and sizes a frameless window of exactly its resolution itself. Fixing the
// window afterwards does not hold: the game puts its border back and resizes its swapchain to fit.

static void ForceWindowedConfig()
{
    const std::wstring dir = DocumentsFolder() + L"\\My Games\\Styx\\StyxGame\\Config\\";
    const std::wstring sys = dir + L"StyxSystemSettings.ini";
    if (GetFileAttributesW(sys.c_str()) != INVALID_FILE_ATTRIBUTES)
        WritePrivateProfileStringW(L"SystemSettings", L"Fullscreen", L"False", sys.c_str());

    // StyxSettings.ini repeats the key "SettingValues" per setting, so it is edited as text.
    const std::wstring menu = dir + L"StyxSettings.ini";
    FILE* f = nullptr;
    if (_wfopen_s(&f, menu.c_str(), L"rb") != 0 || !f)
        return;
    std::string text;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;)
        text.append(buf, n);
    fclose(f);
    const std::string from = "SettingValues=(Key=\"Fullscreen\",CurrentValue=1,LastValue=1,";
    const std::string to = "SettingValues=(Key=\"Fullscreen\",CurrentValue=0,LastValue=0,";
    bool changed = false;
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) {
        if (at >= 8 && text.compare(at - 8, 8, "Original") == 0)
            continue;  // OriginalSettingValues: the game's defaults, left alone
        text.replace(at, from.size(), to);
        changed = true;
    }
    if (changed && _wfopen_s(&f, menu.c_str(), L"wb") == 0 && f) {
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    }
    Log("display: windowed mode set in the game's settings%s", changed ? " (was fullscreen)" : "");
}

static constexpr LONG_PTR kFrameStyles = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
static constexpr LONG_PTR kFrameExStyles = WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;

using SetWindowLongW_t = LONG(WINAPI*)(HWND, int, LONG);
using SetWindowLongPtrW_t = LONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
using SystemParametersInfoW_t = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT);
static SetWindowLongW_t g_realSetWindowLongW = SetWindowLongW;
static SetWindowLongPtrW_t g_realSetWindowLongPtrW = SetWindowLongPtrW;
static SystemParametersInfoW_t g_realSystemParametersInfoW = SystemParametersInfoW;

static bool IsTopLevel(HWND hwnd)
{
    return hwnd != nullptr && GetParent(hwnd) == nullptr && GetWindow(hwnd, GW_OWNER) == nullptr;
}

static LONG_PTR StripFrame(HWND hwnd, int index, LONG_PTR value)
{
    if (!IsTopLevel(hwnd))
        return value;
    if (index == GWL_STYLE && (value & WS_CHILD) == 0)
        return (value & ~kFrameStyles) | WS_POPUP;
    if (index == GWL_EXSTYLE)
        return value & ~kFrameExStyles;
    return value;
}

static BOOL WINAPI HookAdjustWindowRect(LPRECT, DWORD, BOOL) { return TRUE; }
static BOOL WINAPI HookAdjustWindowRectEx(LPRECT, DWORD, BOOL, DWORD) { return TRUE; }

static LONG WINAPI HookSetWindowLongW(HWND hwnd, int index, LONG value)
{
    return g_realSetWindowLongW(hwnd, index, static_cast<LONG>(StripFrame(hwnd, index, value)));
}

static LONG_PTR WINAPI HookSetWindowLongPtrW(HWND hwnd, int index, LONG_PTR value)
{
    return g_realSetWindowLongPtrW(hwnd, index, StripFrame(hwnd, index, value));
}

static BOOL WINAPI HookSystemParametersInfoW(UINT action, UINT param, PVOID data, UINT winIni)
{
    if (action == SPI_GETWORKAREA && data != nullptr) {
        MONITORINFO mi { sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            *static_cast<RECT*>(data) = mi.rcMonitor;
            return TRUE;
        }
    }
    return g_realSystemParametersInfoW(action, param, data, winIni);
}

// The game centers its window on the desktop; a window the size of a monitor goes to that monitor's corner.
static void SnapToMonitor(int& x, int& y, int w, int h)
{
    RECT want { x, y, x + w, y + h };
    MONITORINFO mi { sizeof(mi) };
    if (!GetMonitorInfoW(MonitorFromRect(&want, MONITOR_DEFAULTTOPRIMARY), &mi))
        return;
    const RECT& m = mi.rcMonitor;
    if (w == m.right - m.left && h == m.bottom - m.top) {
        x = m.left;
        y = m.top;
    }
}

using CreateWindowExW_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using SetWindowPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using MoveWindow_t = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
static CreateWindowExW_t g_realCreateWindowExW = CreateWindowExW;
static SetWindowPos_t g_realSetWindowPos = SetWindowPos;
static MoveWindow_t g_realMoveWindow = MoveWindow;

// Moves that do not come from the game's own calls (the graphics stack re-centres the window after its
// swapchain is created) are caught in the game window's procedure, which runs in the window's own thread.
static WNDPROC g_gameWndProc = nullptr;
static HWND g_gameHwnd = nullptr;

static LRESULT CALLBACK GameWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_WINDOWPOSCHANGING && !IsIconic(hwnd)) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        if ((pos->flags & SWP_NOMOVE) == 0) {
            int w = pos->cx, h = pos->cy;
            if (pos->flags & SWP_NOSIZE) {
                RECT r {};
                GetWindowRect(hwnd, &r);
                w = r.right - r.left;
                h = r.bottom - r.top;
            }
            SnapToMonitor(pos->x, pos->y, w, h);
        }
    }
    return CallWindowProcW(g_gameWndProc, hwnd, msg, wp, lp);
}

static HWND WINAPI HookCreateWindowExW(DWORD exStyle, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w, int h,
                                       HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    const bool gameWindow = parent == nullptr && (style & WS_CHILD) == 0 && (style & WS_CAPTION) == WS_CAPTION;
    if (parent == nullptr && (style & WS_CHILD) == 0) {
        style = static_cast<DWORD>((style & ~kFrameStyles) | WS_POPUP);
        exStyle = static_cast<DWORD>(exStyle & ~kFrameExStyles);
        if (x != CW_USEDEFAULT && w != CW_USEDEFAULT)
            SnapToMonitor(x, y, w, h);
    }
    HWND hwnd = g_realCreateWindowExW(exStyle, cls, name, style, x, y, w, h, parent, menu, inst, param);
    if (hwnd != nullptr && gameWindow && g_gameWndProc == nullptr) {
        g_gameWndProc = reinterpret_cast<WNDPROC>(
            g_realSetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&GameWndProc)));
        g_gameHwnd = hwnd;
        Log("display: game window %p created without frame", hwnd);
    }
    return hwnd;
}

// Last line of defence: a window of the monitor's size that something moved off the monitor's corner
// is put back. Only the position changes, so the game sees no resize.
static DWORD WINAPI WindowWatchdog(LPVOID)
{
    int corrections = 0;
    for (;;) {
        Sleep(250);
        HWND hwnd = g_gameHwnd;
        if (hwnd == nullptr || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd))
            continue;
        RECT r {};
        GetWindowRect(hwnd, &r);
        int x = r.left, y = r.top;
        SnapToMonitor(x, y, r.right - r.left, r.bottom - r.top);
        if (x == r.left && y == r.top)
            continue;
        g_realSetWindowPos(hwnd, nullptr, x, y, 0, 0,
                           SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
        if (++corrections <= 5)
            Log("display: window moved to %ld,%ld, put back at %d,%d", r.left, r.top, x, y);
    }
}

static BOOL WINAPI HookSetWindowPos(HWND hwnd, HWND after, int x, int y, int w, int h, UINT flags)
{
    if (IsTopLevel(hwnd) && (flags & (SWP_NOMOVE | SWP_NOSIZE)) == 0)
        SnapToMonitor(x, y, w, h);
    return g_realSetWindowPos(hwnd, after, x, y, w, h, flags);
}

static BOOL WINAPI HookMoveWindow(HWND hwnd, int x, int y, int w, int h, BOOL repaint)
{
    if (IsTopLevel(hwnd))
        SnapToMonitor(x, y, w, h);
    return g_realMoveWindow(hwnd, x, y, w, h, repaint);
}

static bool WriteSlot(void** slot, void* value);

// Points one user32 import of the game's exe at a hook; returns the previous target (null if not imported).
static void* HookGameImport(const char* name, void* hook)
{
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0)
        return nullptr;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name != 0; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "user32.dll") != 0 || imp->OriginalFirstThunk == 0)
            continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;
            auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(byName->Name), name) != 0)
                continue;
            void* prev = reinterpret_cast<void*>(slots->u1.Function);
            return WriteSlot(reinterpret_cast<void**>(&slots->u1.Function), hook) ? prev : nullptr;
        }
    }
    return nullptr;
}

static void InstallBorderless()
{
    ForceWindowedConfig();
    int hooked = 0;
    hooked += HookGameImport("AdjustWindowRect", reinterpret_cast<void*>(&HookAdjustWindowRect)) != nullptr;
    hooked += HookGameImport("AdjustWindowRectEx", reinterpret_cast<void*>(&HookAdjustWindowRectEx)) != nullptr;
    if (void* p = HookGameImport("SetWindowLongW", reinterpret_cast<void*>(&HookSetWindowLongW))) {
        g_realSetWindowLongW = reinterpret_cast<SetWindowLongW_t>(p);
        ++hooked;
    }
    if (void* p = HookGameImport("SetWindowLongPtrW", reinterpret_cast<void*>(&HookSetWindowLongPtrW))) {
        g_realSetWindowLongPtrW = reinterpret_cast<SetWindowLongPtrW_t>(p);
        ++hooked;
    }
    if (void* p = HookGameImport("SystemParametersInfoW", reinterpret_cast<void*>(&HookSystemParametersInfoW))) {
        g_realSystemParametersInfoW = reinterpret_cast<SystemParametersInfoW_t>(p);
        ++hooked;
    }
    if (void* p = HookGameImport("CreateWindowExW", reinterpret_cast<void*>(&HookCreateWindowExW))) {
        g_realCreateWindowExW = reinterpret_cast<CreateWindowExW_t>(p);
        ++hooked;
    }
    if (void* p = HookGameImport("SetWindowPos", reinterpret_cast<void*>(&HookSetWindowPos))) {
        g_realSetWindowPos = reinterpret_cast<SetWindowPos_t>(p);
        ++hooked;
    }
    if (void* p = HookGameImport("MoveWindow", reinterpret_cast<void*>(&HookMoveWindow))) {
        g_realMoveWindow = reinterpret_cast<MoveWindow_t>(p);
        ++hooked;
    }
    Log("display: borderless window, %d of 8 window imports hooked", hooked);
    if (HANDLE t = CreateThread(nullptr, 0, WindowWatchdog, nullptr, 0, nullptr))
        CloseHandle(t);
}

// ---------------------------------------------------------------- physics step

using PFN_SetTiming = void(__fastcall*)(void* scene, float maxTimestep, uint32_t maxIter, int method);
static PFN_SetTiming g_origSetTiming = nullptr;
static void** g_setTimingSlot = nullptr;
static float g_minStep = 0.0f;

static void __fastcall HookSetTiming(void* scene, float maxTimestep, uint32_t maxIter, int method)
{
    if (method == 0 /* NX_TIMESTEP_FIXED */ && maxTimestep < g_minStep) {
        maxTimestep = g_minStep;
        if (maxIter < 8)
            maxIter = 8;  // enough steps when frames get slower again
    }
    g_origSetTiming(scene, maxTimestep, maxIter, method);
}

static bool WriteSlot(void** slot, void* value)
{
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// Returns true when done (installed or not applicable).
static bool TryInstallPhysicsFix()
{
    HMODULE physx = GetModuleHandleW(L"PhysXCore64.dll");
    if (!physx)
        return false;
    // NpScene vtable slot 82 of the PhysXCore64.dll shipped with Styx; verify it points at NpScene::setTiming.
    const uintptr_t base = reinterpret_cast<uintptr_t>(physx);
    void** slot = reinterpret_cast<void**>(base + 0x31d758);
    if (reinterpret_cast<uintptr_t>(*slot) != base + 0x153890) {
        Log("physics: unknown PhysXCore64.dll build, fix not installed");
        return true;
    }
    g_origSetTiming = reinterpret_cast<PFN_SetTiming>(*slot);
    if (!WriteSlot(slot, reinterpret_cast<void*>(&HookSetTiming))) {
        Log("physics: VirtualProtect failed, fix not installed");
        return true;
    }
    g_setTimingSlot = slot;
    Log("physics: fixed step of at least 1/%d s installed", g_physicsRate);
    return true;
}

static DWORD WINAPI PhysicsWatcher(LPVOID)
{
    // PhysXCore64.dll is loaded by the engine during start-up; wait for it (up to 10 minutes).
    for (int i = 0; i < 6000; ++i) {
        if (TryInstallPhysicsFix())
            return 0;
        Sleep(100);
    }
    Log("physics: PhysXCore64.dll never loaded");
    return 0;
}

// ---------------------------------------------------------------- dinput8 forwarding

static HMODULE g_realDinput = nullptr;

static FARPROC Real(const char* name)
{
    if (!g_realDinput) {
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat_s(path, L"\\dinput8.dll");
        g_realDinput = LoadLibraryW(path);
    }
    return g_realDinput ? GetProcAddress(g_realDinput, name) : nullptr;
}

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD version, REFIID riid, LPVOID* out, LPUNKNOWN outer)
{
    using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    auto fn = reinterpret_cast<Fn>(Real("DirectInput8Create"));
    return fn ? fn(inst, version, riid, out, outer) : E_FAIL;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    using Fn = HRESULT(WINAPI*)();
    auto fn = reinterpret_cast<Fn>(Real("DllCanUnloadNow"));
    return fn ? fn() : S_FALSE;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* out)
{
    using Fn = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
    auto fn = reinterpret_cast<Fn>(Real("DllGetClassObject"));
    return fn ? fn(clsid, riid, out) : CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT WINAPI DllRegisterServer()
{
    using Fn = HRESULT(WINAPI*)();
    auto fn = reinterpret_cast<Fn>(Real("DllRegisterServer"));
    return fn ? fn() : E_FAIL;
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    using Fn = HRESULT(WINAPI*)();
    auto fn = reinterpret_cast<Fn>(Real("DllUnregisterServer"));
    return fn ? fn() : E_FAIL;
}

// ---------------------------------------------------------------- entry

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(module, path, MAX_PATH);
        g_dir = path;
        g_dir.resize(g_dir.find_last_of(L'\\') + 1);
        LoadSettings();
        Log("Styx Engine Fix loaded (fps limit %d, physics rate %d Hz)", g_fpsLimit, g_physicsRate);
        ApplyFpsLimit();
        if (g_borderless)
            InstallBorderless();
        if (g_physicsRate > 0) {
            g_minStep = 1.0f / static_cast<float>(g_physicsRate);
            if (HANDLE t = CreateThread(nullptr, 0, PhysicsWatcher, nullptr, 0, nullptr))
                CloseHandle(t);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_setTimingSlot)
            WriteSlot(g_setTimingSlot, reinterpret_cast<void*>(g_origSetTiming));
    }
    return TRUE;
}
