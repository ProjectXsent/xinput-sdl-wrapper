#include "common.h"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <share.h>
#include "MinHook.h"

#ifdef _MSC_VER
#include <intrin.h>
#define CALLER_ADDRESS() _ReturnAddress()
#else
#define CALLER_ADDRESS() __builtin_return_address(0)
#endif

wchar_t g_dir[MAX_PATH];
int g_logLevel = LOG_DEBUG;
static bool g_bypassHooks = true;
static bool g_hookLoad = true;
static HMODULE g_self = nullptr;
static FILE* g_file = nullptr;

void Log(const char* fmt, ...)
{
    if (g_logLevel <= LOG_OFF) return;
    static SRWLOCK lock = SRWLOCK_INIT;
    SYSTEMTIME t;
    GetLocalTime(&t);
    AcquireSRWLockExclusive(&lock);
    if (!g_file) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%lsxinput_sdl.log", g_dir);
        g_file = _wfsopen(path, L"a", _SH_DENYNO);   // kept open; readable while the game runs
    }
    if (g_file) {
        fprintf(g_file, "%02u:%02u:%02u.%03u [t%5lu] ", t.wHour, t.wMinute, t.wSecond,
                t.wMilliseconds, GetCurrentThreadId());
        va_list args;
        va_start(args, fmt);
        vfprintf(g_file, fmt, args);
        va_end(args);
        fputc('\n', g_file);
        fflush(g_file);                              // nothing is lost if the game crashes
    }
    ReleaseSRWLockExclusive(&lock);
}

static void LoadConfig(HMODULE self)
{
    g_self = self;
    GetModuleFileNameW(self, g_dir, MAX_PATH);
    if (wchar_t* slash = wcsrchr(g_dir, L'\\')) slash[1] = 0;

    wchar_t ini[MAX_PATH], logPath[MAX_PATH];
    swprintf(ini, MAX_PATH, L"%lsxinput_sdl.ini", g_dir);
    auto read = [&ini](const wchar_t* key, int def) {
        return (int)GetPrivateProfileIntW(L"Main", key, def, ini);
    };
    g_bypassHooks = read(L"BypassOverlayHooks", 1) != 0;
    g_hookLoad    = read(L"HookLoadLibrary", 1) != 0;

    // LogLevel accepts a number (0-3) or a name (Off, Info, Debug, Trace).
    wchar_t level[32];
    GetPrivateProfileStringW(L"Main", L"LogLevel", L"Debug", level, 32, ini);
    if (!_wcsicmp(level, L"Off"))        g_logLevel = LOG_OFF;
    else if (!_wcsicmp(level, L"Info"))  g_logLevel = LOG_INFO;
    else if (!_wcsicmp(level, L"Debug")) g_logLevel = LOG_DEBUG;
    else if (!_wcsicmp(level, L"Trace")) g_logLevel = LOG_TRACE;
    else {
        const int n = _wtoi(level);
        g_logLevel = n < LOG_OFF ? LOG_OFF : n > LOG_TRACE ? LOG_TRACE : n;
    }

    swprintf(logPath, MAX_PATH, L"%lsxinput_sdl.log", g_dir);
    DeleteFileW(logPath);
}

// ---- input logging ----

static int Direction(SHORT v) { return v > 12000 ? 2 : v < -12000 ? 0 : 1; }

void LogGamepad(const char* who, DWORD slot, const XINPUT_GAMEPAD& g, DWORD& lastKey)
{
    if (g_logLevel < LOG_DEBUG) return;
    // Only meaningful changes, so stick noise does not flood the log.
    const DWORD key = g.wButtons
        | (DWORD)(g.bLeftTrigger > 30) << 16 | (DWORD)(g.bRightTrigger > 30) << 17
        | (DWORD)(Direction(g.sThumbLX) ^ 1) << 18 | (DWORD)(Direction(g.sThumbLY) ^ 1) << 20
        | (DWORD)(Direction(g.sThumbRX) ^ 1) << 22 | (DWORD)(Direction(g.sThumbRY) ^ 1) << 24;
    if (key == lastKey) return;
    lastKey = key;

    static const struct { WORD bit; const char* name; } names[] = {
        { XINPUT_GAMEPAD_A, "A" }, { XINPUT_GAMEPAD_B, "B" }, { XINPUT_GAMEPAD_X, "X" },
        { XINPUT_GAMEPAD_Y, "Y" }, { XINPUT_GAMEPAD_LEFT_SHOULDER, "LB" },
        { XINPUT_GAMEPAD_RIGHT_SHOULDER, "RB" }, { XINPUT_GAMEPAD_BACK, "Back" },
        { XINPUT_GAMEPAD_START, "Start" }, { XINPUT_GAMEPAD_LEFT_THUMB, "L3" },
        { XINPUT_GAMEPAD_RIGHT_THUMB, "R3" }, { XINPUT_GAMEPAD_DPAD_UP, "Up" },
        { XINPUT_GAMEPAD_DPAD_DOWN, "Down" }, { XINPUT_GAMEPAD_DPAD_LEFT, "Left" },
        { XINPUT_GAMEPAD_DPAD_RIGHT, "Right" },
    };
    char buttons[128] = "";
    for (const auto& n : names)
        if (g.wButtons & n.bit) { strcat(buttons, " "); strcat(buttons, n.name); }
    Log("%s slot %lu: buttons=[%s ] LT=%u RT=%u LS=(%d,%d) RS=(%d,%d)", who, slot, buttons,
        g.bLeftTrigger, g.bRightTrigger, g.sThumbLX, g.sThumbLY, g.sThumbRX, g.sThumbRY);
}

// ---- XInput implementation and call counts ----

#define LOG_FIRST_CALL(...) \
    do { static LONG once = 0; if (!InterlockedExchange(&once, 1)) Log(__VA_ARGS__); } while (0)

namespace {

struct Counters {
    std::atomic<unsigned> state{0}, stateNoPad{0}, rumble{0}, caps{0}, enable{0};
    std::atomic<unsigned> viaImport{0};   // calls that came through a redirected import
};
Counters g_calls;

DWORD GetStateImpl(DWORD index, XINPUT_STATE* state)
{
    ++g_calls.state;
    if (!state || index >= XUSER_MAX_COUNT) return ERROR_BAD_ARGUMENTS;
    Pad_Start();
    const bool ok = Pad_GetState(index, state);

    static std::atomic<int> reported[XUSER_MAX_COUNT];   // 0 none, 1 no pad, 2 connected
    const int now = ok ? 2 : 1;
    if (reported[index].exchange(now) != now)
        Log("XInputGetState(%lu): %s", index, ok ? "pad connected" : "no pad");
    if (!ok) { ++g_calls.stateNoPad; return ERROR_DEVICE_NOT_CONNECTED; }

    static DWORD lastKey[XUSER_MAX_COUNT];
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    LogGamepad("Game received", index, state->Gamepad, lastKey[index]);
    ReleaseSRWLockExclusive(&lock);
    return ERROR_SUCCESS;
}

DWORD SetStateImpl(DWORD index, XINPUT_VIBRATION* vib)
{
    ++g_calls.rumble;
    if (!vib || index >= XUSER_MAX_COUNT) return ERROR_BAD_ARGUMENTS;
    Pad_Start();
    return Pad_SetRumble(index, vib->wLeftMotorSpeed, vib->wRightMotorSpeed)
        ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

DWORD GetCapabilitiesImpl(DWORD index, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    ++g_calls.caps;
    if (!caps || index >= XUSER_MAX_COUNT || (flags && flags != XINPUT_FLAG_GAMEPAD))
        return ERROR_BAD_ARGUMENTS;
    Pad_Start();
    XINPUT_STATE state;
    if (!Pad_GetState(index, &state)) return ERROR_DEVICE_NOT_CONNECTED;

    *caps = {};
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xF3FF;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 0xFF;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = (SHORT)0xFFC0;
    caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = (SHORT)0xFFC0;
    caps->Vibration.wLeftMotorSpeed = caps->Vibration.wRightMotorSpeed = 0xFF;
    return ERROR_SUCCESS;
}

void EnableImpl(BOOL enable)
{
    ++g_calls.enable;
    Pad_Enable(enable != FALSE);
}

// ---- private entry points for the game's import table ----
// Steam's overlay can patch this DLL's exports so calls go to its own handler and
// never reach us. These functions are not exported, so there is nothing for it to
// find. Each one counts, which also stops the linker from folding it into the
// identical-looking export.

DWORD WINAPI Game_GetState(DWORD index, XINPUT_STATE* state)
{
    ++g_calls.viaImport;
    LOG_FIRST_CALL("Game called XInputGetState (redirected import)");
    return GetStateImpl(index, state);
}
DWORD WINAPI Game_SetState(DWORD index, XINPUT_VIBRATION* vib)
{
    ++g_calls.viaImport;
    LOG_FIRST_CALL("Game called XInputSetState (redirected import)");
    return SetStateImpl(index, vib);
}
DWORD WINAPI Game_GetCapabilities(DWORD index, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    ++g_calls.viaImport;
    LOG_FIRST_CALL("Game called XInputGetCapabilities (redirected import)");
    return GetCapabilitiesImpl(index, flags, caps);
}
void WINAPI Game_Enable(BOOL enable)
{
    ++g_calls.viaImport;
    LOG_FIRST_CALL("Game called XInputEnable(%d) (redirected import)", enable);
    EnableImpl(enable);
}

template <class T>
T* Rva(HMODULE m, DWORD rva) { return reinterpret_cast<T*>(reinterpret_cast<BYTE*>(m) + rva); }

const IMAGE_DATA_DIRECTORY& Directory(HMODULE m, int which)
{
    auto* nt = Rva<IMAGE_NT_HEADERS>(m, Rva<IMAGE_DOS_HEADER>(m, 0)->e_lfanew);
    return nt->OptionalHeader.DataDirectory[which];
}

void ModuleOf(const void* addr, char* out, size_t n)
{
    HMODULE m = nullptr;
    char path[MAX_PATH] = {};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &m) &&
        GetModuleFileNameA(m, path, MAX_PATH))
        snprintf(out, n, "%s", path);
    else
        snprintf(out, n, "no module (trampoline or injected code)");
}

// Name of our export with this ordinal.
const char* ExportName(DWORD ordinal)
{
    switch (ordinal) {            // matches exports.def
        case 2: return "XInputGetState";
        case 3: return "XInputSetState";
        case 4: return "XInputGetCapabilities";
        case 5: return "XInputEnable";
        default: return nullptr;
    }
}

void* PrivateFor(const char* name)
{
    if (!name) return nullptr;
    if (!strcmp(name, "XInputGetState")) return (void*)Game_GetState;
    if (!strcmp(name, "XInputSetState")) return (void*)Game_SetState;
    if (!strcmp(name, "XInputGetCapabilities")) return (void*)Game_GetCapabilities;
    if (!strcmp(name, "XInputEnable")) return (void*)Game_Enable;
    return nullptr;
}

// Called from DllMain (the exe's imports are resolved by then), then by the SDL thread.
void RedirectGameImports()
{
    HMODULE exe = GetModuleHandleW(nullptr);
    const IMAGE_DATA_DIRECTORY& dir = Directory(exe, IMAGE_DIRECTORY_ENTRY_IMPORT);
    char path[MAX_PATH] = {};
    GetModuleFileNameA(g_self, path, MAX_PATH);
    const char* self = strrchr(path, '\\');
    self = self ? self + 1 : path;

    bool imported = false;
    auto* imp = dir.Size ? Rva<IMAGE_IMPORT_DESCRIPTOR>(exe, dir.VirtualAddress) : nullptr;
    for (; imp && imp->Name; ++imp) {
        if (lstrcmpiA(Rva<const char>(exe, imp->Name), self) || !imp->OriginalFirstThunk) continue;
        imported = true;
        auto* names = Rva<IMAGE_THUNK_DATA>(exe, imp->OriginalFirstThunk);
        auto* slots = Rva<IMAGE_THUNK_DATA>(exe, imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            const char* name = IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)
                ? ExportName((DWORD)IMAGE_ORDINAL(names->u1.Ordinal))
                : (const char*)Rva<IMAGE_IMPORT_BY_NAME>(exe, (DWORD)names->u1.AddressOfData)->Name;
            void* mine = PrivateFor(name);
            void* now = (void*)slots->u1.Function;
            if (!mine || now == mine) continue;
            DWORD old;
            if (!VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                Log("Import of %s: VirtualProtect failed (error %lu)", name, GetLastError());
                continue;
            }
            InterlockedExchangePointer((void**)&slots->u1.Function, mine);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            char was[MAX_PATH];
            ModuleOf(now, was, sizeof(was));
            Log("Redirected the game's import of %s (pointed into %s)", name, was);
        }
    }
    static bool told = false;
    if (!told) {
        told = true;
        if (!imported) Log("The exe does not import %s directly; nothing to redirect", self);
    }
}

// ---- LoadLibrary / GetProcAddress hooks ----
// A game that loads XInput at run time (LoadLibrary, then GetProcAddress) has no import
// table entry for RedirectGameImports to change. These hooks cover that case: loading
// any XInput DLL name returns this DLL, and GetProcAddress on it returns the private
// functions above, which the overlay cannot patch.

decltype(&LoadLibraryA)   oLoadLibraryA = nullptr;
decltype(&LoadLibraryW)   oLoadLibraryW = nullptr;
decltype(&LoadLibraryExA) oLoadLibraryExA = nullptr;
decltype(&LoadLibraryExW) oLoadLibraryExW = nullptr;
FARPROC (WINAPI* oGetProcAddress)(HMODULE, LPCSTR) = nullptr;

// True for xinput1_1/1_2/1_3/1_4/9_1_0, with or without folder and ".dll".
bool IsXInputName(const wchar_t* path)
{
    const wchar_t* base = path;
    for (const wchar_t* p = path; *p; ++p)
        if (*p == L'\\' || *p == L'/') base = p + 1;
    static const wchar_t* const names[] = { L"xinput1_1", L"xinput1_2", L"xinput1_3",
                                            L"xinput1_4", L"xinput9_1_0" };
    for (const wchar_t* n : names) {
        const size_t len = wcslen(n);
        if (_wcsnicmp(base, n, len)) continue;
        if (!base[len] || !_wcsicmp(base + len, L".dll")) return true;
    }
    return false;
}

bool ToWide(const char* in, wchar_t* out)
{
    return MultiByteToWideChar(CP_ACP, 0, in, -1, out, MAX_PATH) > 0;
}

// Only the game's own code is redirected. This DLL and SDL load the real xinput1_4.dll
// themselves, and handing them this DLL would loop; Windows' own modules are left alone.
bool CallerIsGame(const void* caller)
{
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(caller), &m))
        return true;                        // not inside any module: packed or generated code
    if (m == g_self || m == GetModuleHandleW(L"SDL3.dll")) return false;
    wchar_t path[MAX_PATH], win[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(win, MAX_PATH);
    if (GetModuleFileNameW(m, path, MAX_PATH) && n && n < MAX_PATH && !_wcsnicmp(path, win, n))
        return false;
    return true;
}

// This DLL's handle, loaded through the original function so the reference count is right.
HMODULE LoadSelf(const wchar_t* requested, const char* api, const void* caller)
{
    wchar_t self[MAX_PATH];
    if (!GetModuleFileNameW(g_self, self, MAX_PATH)) return nullptr;
    HMODULE h = oLoadLibraryW(self);
    static std::atomic<int> logged{0};
    if (h && logged++ < 8) {
        char who[MAX_PATH];
        ModuleOf(caller, who, sizeof(who));
        Log("%s(%ls) from %s: handed back this DLL", api, requested, who);
    }
    return h;
}

HMODULE WINAPI hkLoadLibraryA(LPCSTR name)
{
    const void* caller = CALLER_ADDRESS();
    wchar_t w[MAX_PATH];
    if (name && ToWide(name, w) && IsXInputName(w) && CallerIsGame(caller))
        if (HMODULE h = LoadSelf(w, "LoadLibraryA", caller)) return h;
    return oLoadLibraryA(name);
}

HMODULE WINAPI hkLoadLibraryW(LPCWSTR name)
{
    const void* caller = CALLER_ADDRESS();
    if (name && IsXInputName(name) && CallerIsGame(caller))
        if (HMODULE h = LoadSelf(name, "LoadLibraryW", caller)) return h;
    return oLoadLibraryW(name);
}

constexpr DWORD kNotCode = LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE |
                           LOAD_LIBRARY_AS_IMAGE_RESOURCE;

HMODULE WINAPI hkLoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags)
{
    const void* caller = CALLER_ADDRESS();
    wchar_t w[MAX_PATH];
    if (name && !(flags & kNotCode) && ToWide(name, w) && IsXInputName(w) && CallerIsGame(caller))
        if (HMODULE h = LoadSelf(w, "LoadLibraryExA", caller)) return h;
    return oLoadLibraryExA(name, file, flags);
}

HMODULE WINAPI hkLoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    const void* caller = CALLER_ADDRESS();
    if (name && !(flags & kNotCode) && IsXInputName(name) && CallerIsGame(caller))
        if (HMODULE h = LoadSelf(name, "LoadLibraryExW", caller)) return h;
    return oLoadLibraryExW(name, file, flags);
}

FARPROC WINAPI hkGetProcAddress(HMODULE module, LPCSTR name)
{
    if (g_bypassHooks && module == g_self && name) {
        const char* fn = (ULONG_PTR)name < 0x10000 ? ExportName((DWORD)(ULONG_PTR)name) : name;
        if (void* mine = PrivateFor(fn)) {
            LOG_FIRST_CALL("Game looked up %s with GetProcAddress: private entry point returned", fn);
            return (FARPROC)mine;
        }
    }
    return oGetProcAddress(module, name);
}

bool HookApi(LPCWSTR dll, const char* func, void* detour, void** original)
{
    MH_STATUS status = MH_CreateHookApi(dll, func, detour, original);
    if (status == MH_OK)
        status = MH_EnableHook((LPVOID)GetProcAddress(GetModuleHandleW(dll), func));
    if (status != MH_OK) Log("Hooking %s failed: %s", func, MH_StatusToString(status));
    return status == MH_OK;
}

void InstallLoadHooks()
{
    const bool a  = HookApi(L"kernel32", "LoadLibraryA",   (void*)hkLoadLibraryA,   (void**)&oLoadLibraryA);
    const bool w  = HookApi(L"kernel32", "LoadLibraryW",   (void*)hkLoadLibraryW,   (void**)&oLoadLibraryW);
    const bool ea = HookApi(L"kernel32", "LoadLibraryExA", (void*)hkLoadLibraryExA, (void**)&oLoadLibraryExA);
    const bool ew = HookApi(L"kernel32", "LoadLibraryExW", (void*)hkLoadLibraryExW, (void**)&oLoadLibraryExW);
    const bool gp = HookApi(L"kernel32", "GetProcAddress", (void*)hkGetProcAddress, (void**)&oGetProcAddress);
    Log("Hooks: LoadLibraryA=%d LoadLibraryW=%d LoadLibraryExA=%d LoadLibraryExW=%d GetProcAddress=%d",
        a, w, ea, ew, gp);
}

} // namespace

// ---- XInput exports (ordinals are assigned in exports.def) ----

extern "C" DWORD WINAPI Proxy_GetState(DWORD index, XINPUT_STATE* state)
{
    LOG_FIRST_CALL("Game called XInputGetState (export)");
    return GetStateImpl(index, state);
}

extern "C" DWORD WINAPI Proxy_SetState(DWORD index, XINPUT_VIBRATION* vib)
{
    LOG_FIRST_CALL("Game called XInputSetState (export)");
    return SetStateImpl(index, vib);
}

extern "C" DWORD WINAPI Proxy_GetCapabilities(DWORD index, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    LOG_FIRST_CALL("Game called XInputGetCapabilities (export)");
    return GetCapabilitiesImpl(index, flags, caps);
}

extern "C" void WINAPI Proxy_Enable(BOOL enable)
{
    LOG_FIRST_CALL("Game called XInputEnable(%d) (export)", enable);
    EnableImpl(enable);
}

// ---- periodic work, on the SDL thread ----

// Bytes of each export as loaded, to report anything that patches them later.
static struct Probe { const char* name; const BYTE* fn; BYTE orig[16]; bool told; } g_probes[] = {
    { "XInputGetState",        (const BYTE*)Proxy_GetState,        {}, false },
    { "XInputSetState",        (const BYTE*)Proxy_SetState,        {}, false },
    { "XInputGetCapabilities", (const BYTE*)Proxy_GetCapabilities, {}, false },
    { "XInputEnable",          (const BYTE*)Proxy_Enable,          {}, false },
};

void Proxy_Tick()
{
    const ULONGLONG now = GetTickCount64();
    static ULONGLONG lastRedirect = 0, lastReport = now;

    if (now - lastRedirect >= 250) {
        lastRedirect = now;
        if (g_bypassHooks) RedirectGameImports();   // again, in case something rewrote them
        for (auto& p : g_probes) {
            if (p.told || !memcmp(p.fn, p.orig, sizeof(p.orig))) continue;
            p.told = true;
            Log("Export %s was patched by another module (first bytes %02X %02X %02X %02X %02X %02X)",
                p.name, p.fn[0], p.fn[1], p.fn[2], p.fn[3], p.fn[4], p.fn[5]);
        }
    }

    if (g_logLevel < LOG_DEBUG || now - lastReport < 5000) return;
    lastReport = now;
    const unsigned state = g_calls.state.exchange(0), noPad = g_calls.stateNoPad.exchange(0),
                   rumble = g_calls.rumble.exchange(0), caps = g_calls.caps.exchange(0),
                   enable = g_calls.enable.exchange(0), viaImport = g_calls.viaImport.exchange(0);
    Log("Calls in the last 5 s: GetState=%u (no pad %u) SetState=%u GetCapabilities=%u Enable=%u"
        " | through redirected imports=%u", state, noPad, rumble, caps, enable, viaImport);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        LoadConfig(inst);
        // Hook now so the game's first DirectInput call is caught. The SDL thread
        // does not exist yet, so MinHook has none of ours to suspend.
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        Log("Proxy loaded into %ls (%u-bit, pid %lu)", exe, (unsigned)(sizeof(void*) * 8),
            GetCurrentProcessId());
        Log("Config: BypassOverlayHooks=%d HookLoadLibrary=%d LogLevel=%d",
            g_bypassHooks, g_hookLoad, g_logLevel);
        Log("Steam overlay loaded: %s",
            GetModuleHandleW(sizeof(void*) == 8 ? L"GameOverlayRenderer64.dll"
                                                : L"GameOverlayRenderer.dll") ? "yes" : "no");
        for (auto& p : g_probes) memcpy(p.orig, p.fn, sizeof(p.orig));
        if (g_bypassHooks) RedirectGameImports();
        Spoof_Install();               // also initializes MinHook
        if (g_hookLoad) InstallLoadHooks();
        // The thread only starts running once the loader lock is released.
        Pad_Launch();
    }
    return TRUE;
}
