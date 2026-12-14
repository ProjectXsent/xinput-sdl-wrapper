#include "common.h"
#include <cstdarg>
#include <cstdio>

wchar_t g_dir[MAX_PATH];
static bool g_log = true;

void Log(const char* fmt, ...)
{
    if (!g_log) return;
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%lsxinput_sdl.log", g_dir);
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    FILE* f = _wfopen(path, L"a");
    if (!f) { ReleaseSRWLockExclusive(&lock); return; }
    fprintf(f, "[%8lu][t%lu] ", GetTickCount(), GetCurrentThreadId());
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
    ReleaseSRWLockExclusive(&lock);
}

static void LoadConfig(HMODULE self)
{
    GetModuleFileNameW(self, g_dir, MAX_PATH);
    if (wchar_t* slash = wcsrchr(g_dir, L'\\')) slash[1] = 0;

    wchar_t ini[MAX_PATH], logPath[MAX_PATH];
    swprintf(ini, MAX_PATH, L"%lsxinput_sdl.ini", g_dir);
    g_log = GetPrivateProfileIntW(L"Main", L"Log", 1, ini) != 0;

    swprintf(logPath, MAX_PATH, L"%lsxinput_sdl.log", g_dir);
    DeleteFileW(logPath);
}

// ---- XInput exports (ordinals are assigned in exports.def) ----

#define LOG_FIRST_CALL(...) \
    do { static LONG once = 0; if (!InterlockedExchange(&once, 1)) Log(__VA_ARGS__); } while (0)

extern "C" DWORD WINAPI Proxy_GetState(DWORD index, XINPUT_STATE* state)
{
    LOG_FIRST_CALL("Game called XInputGetState");
    if (!state || index >= XUSER_MAX_COUNT) return ERROR_BAD_ARGUMENTS;
    Pad_Start();
    return Pad_GetState(index, state) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_SetState(DWORD index, XINPUT_VIBRATION* vib)
{
    LOG_FIRST_CALL("Game called XInputSetState");
    if (!vib || index >= XUSER_MAX_COUNT) return ERROR_BAD_ARGUMENTS;
    Pad_Start();
    return Pad_SetRumble(index, vib->wLeftMotorSpeed, vib->wRightMotorSpeed)
        ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI Proxy_GetCapabilities(DWORD index, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    LOG_FIRST_CALL("Game called XInputGetCapabilities");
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

extern "C" void WINAPI Proxy_Enable(BOOL enable)
{
    LOG_FIRST_CALL("Game called XInputEnable(%d)", enable);
    Pad_Enable(enable != FALSE);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        LoadConfig(inst);
        // Hook now so the game's first DirectInput call is caught. The SDL thread
        // does not exist yet, so MinHook has none of ours to suspend.
        Log("Proxy loaded");
        Spoof_Install();
        // The thread only starts running once the loader lock is released.
        Pad_Launch();
    }
    return TRUE;
}
