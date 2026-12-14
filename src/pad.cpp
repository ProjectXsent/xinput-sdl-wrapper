#include "common.h"
#include <SDL3/SDL.h>
#include <atomic>
#include <cstdio>

namespace {

struct Slot {
    SDL_Gamepad*   pad = nullptr;       // worker thread only
    SDL_JoystickID id = 0;              // worker thread only
    bool           connected = false;   // below: guarded by g_lock
    XINPUT_STATE   state{};
    DWORD          vidPid = 0;
    WORD           low = 0, high = 0;
    bool           rumbleDirty = false;
    Uint64         rumbleSent = 0;      // worker thread only
};

Slot g_slots[XUSER_MAX_COUNT];
SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<bool> g_enabled{true};
HANDLE g_ready = nullptr;
std::atomic<DWORD> g_sdlThread{0};

void Open(SDL_JoystickID id)
{
    for (auto& s : g_slots)
        if (s.pad && s.id == id) return;

    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        Slot& s = g_slots[i];
        if (s.pad) continue;
        s.pad = SDL_OpenGamepad(id);
        if (!s.pad) { Log("Open failed: %s", SDL_GetError()); return; }
        s.id = id;
        Log("Slot %lu: %s (%04x:%04x)", i, SDL_GetGamepadName(s.pad),
            SDL_GetGamepadVendor(s.pad), SDL_GetGamepadProduct(s.pad));
        AcquireSRWLockExclusive(&g_lock);
        s.connected = true;
        s.vidPid = MAKELONG(SDL_GetGamepadVendor(s.pad), SDL_GetGamepadProduct(s.pad));
        // Keep the packet number moving so the game never mistakes this for old data.
        s.state.Gamepad = {};
        ++s.state.dwPacketNumber;
        s.low = s.high = 0;
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
}

void Close(SDL_JoystickID id)
{
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        Slot& s = g_slots[i];
        if (!s.pad || s.id != id) continue;
        AcquireSRWLockExclusive(&g_lock);
        s.connected = false;
        ReleaseSRWLockExclusive(&g_lock);
        SDL_CloseGamepad(s.pad);
        s.pad = nullptr;
        Log("Slot %lu: disconnected", i);
    }
}

XINPUT_GAMEPAD Read(SDL_Gamepad* p)
{
    static const struct { SDL_GamepadButton sdl; WORD xi; } map[] = {
        { SDL_GAMEPAD_BUTTON_DPAD_UP,        XINPUT_GAMEPAD_DPAD_UP },
        { SDL_GAMEPAD_BUTTON_DPAD_DOWN,      XINPUT_GAMEPAD_DPAD_DOWN },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT,      XINPUT_GAMEPAD_DPAD_LEFT },
        { SDL_GAMEPAD_BUTTON_DPAD_RIGHT,     XINPUT_GAMEPAD_DPAD_RIGHT },
        { SDL_GAMEPAD_BUTTON_START,          XINPUT_GAMEPAD_START },
        { SDL_GAMEPAD_BUTTON_BACK,           XINPUT_GAMEPAD_BACK },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK,     XINPUT_GAMEPAD_LEFT_THUMB },
        { SDL_GAMEPAD_BUTTON_RIGHT_STICK,    XINPUT_GAMEPAD_RIGHT_THUMB },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,  XINPUT_GAMEPAD_LEFT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER },
        { SDL_GAMEPAD_BUTTON_SOUTH,          XINPUT_GAMEPAD_A },
        { SDL_GAMEPAD_BUTTON_EAST,           XINPUT_GAMEPAD_B },
        { SDL_GAMEPAD_BUTTON_WEST,           XINPUT_GAMEPAD_X },
        { SDL_GAMEPAD_BUTTON_NORTH,          XINPUT_GAMEPAD_Y },
    };
    XINPUT_GAMEPAD g{};
    for (const auto& m : map)
        if (SDL_GetGamepadButton(p, m.sdl)) g.wButtons |= m.xi;
    // DS4/DualSense touchpad click doubles as Back.
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_TOUCHPAD)) g.wButtons |= XINPUT_GAMEPAD_BACK;

    auto axis = [p](SDL_GamepadAxis a) { return (int)SDL_GetGamepadAxis(p, a); };
    auto flip = [](int v) { v = -v; return (SHORT)(v > 32767 ? 32767 : v); };
    g.bLeftTrigger  = (BYTE)(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) * 255 / 32767);
    g.bRightTrigger = (BYTE)(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) * 255 / 32767);
    g.sThumbLX = (SHORT)axis(SDL_GAMEPAD_AXIS_LEFTX);
    g.sThumbLY = flip(axis(SDL_GAMEPAD_AXIS_LEFTY));
    g.sThumbRX = (SHORT)axis(SDL_GAMEPAD_AXIS_RIGHTX);
    g.sThumbRY = flip(axis(SDL_GAMEPAD_AXIS_RIGHTY));
    return g;
}

DWORD WINAPI Worker(LPVOID)
{
    g_sdlThread = GetCurrentThreadId();
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    // SDL's RawInput driver would compete with the game's raw input registrations.
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");

    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        Log("SDL_Init failed: %s", SDL_GetError());
        SetEvent(g_ready);
        return 0;
    }

    char db[MAX_PATH * 3];
    wchar_t wdb[MAX_PATH];
    swprintf(wdb, MAX_PATH, L"%lsgamecontrollerdb.txt", g_dir);
    if (WideCharToMultiByte(CP_UTF8, 0, wdb, -1, db, sizeof(db), nullptr, nullptr))
        SDL_AddGamepadMappingsFromFile(db);   // optional file

    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; ++i) Open(ids[i]);
        SDL_free(ids);
    }
    Log("SDL ready, %d gamepad(s)", count);

    bool first = true;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) Open(e.gdevice.which);
            else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) Close(e.gdevice.which);
        }

        const bool enabled = g_enabled.load();
        const Uint64 now = SDL_GetTicks();
        for (auto& s : g_slots) {
            if (!s.pad) continue;
            const XINPUT_GAMEPAD g = Read(s.pad);
            AcquireSRWLockExclusive(&g_lock);
            if (memcmp(&g, &s.state.Gamepad, sizeof(g)) != 0) {
                s.state.Gamepad = g;
                ++s.state.dwPacketNumber;
            }
            const WORD low  = enabled ? s.low  : 0;
            const WORD high = enabled ? s.high : 0;
            const bool send = s.rumbleDirty || ((low || high) && now - s.rumbleSent > 500);
            s.rumbleDirty = false;
            ReleaseSRWLockExclusive(&g_lock);

            // XInput rumble lasts until changed; SDL's expires, so refresh it.
            if (send) {
                SDL_RumbleGamepad(s.pad, low, high, 1000);
                s.rumbleSent = now;
            }
        }

        if (first) { SetEvent(g_ready); first = false; }
        SDL_Delay(2);
    }
}

} // namespace

void Pad_Launch()
{
    g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(t);
    else Log("CreateThread failed: %lu", GetLastError());
}

void Pad_Start()
{
    // Short wait, first call only, so a pad plugged in before launch is there.
    static std::atomic<bool> waited{false};
    if (!waited.exchange(true)) WaitForSingleObject(g_ready, 3000);
}

bool Pad_GetState(DWORD index, XINPUT_STATE* out)
{
    AcquireSRWLockShared(&g_lock);
    const Slot& s = g_slots[index];
    const bool ok = s.connected;
    if (ok) {
        *out = s.state;
        if (!g_enabled.load()) out->Gamepad = {};
    }
    ReleaseSRWLockShared(&g_lock);
    return ok;
}

bool Pad_SetRumble(DWORD index, WORD low, WORD high)
{
    AcquireSRWLockExclusive(&g_lock);
    Slot& s = g_slots[index];
    const bool ok = s.connected;
    if (ok && (s.low != low || s.high != high)) {
        s.low = low;
        s.high = high;
        s.rumbleDirty = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

void Pad_Enable(bool enable)
{
    g_enabled = enable;
    AcquireSRWLockExclusive(&g_lock);
    for (auto& s : g_slots) s.rumbleDirty = true;
    ReleaseSRWLockExclusive(&g_lock);
}

bool Pad_OnSdlThread()
{
    return GetCurrentThreadId() == g_sdlThread.load();
}

bool Pad_HasDevice(DWORD vidPid)
{
    bool found = false;
    AcquireSRWLockShared(&g_lock);
    for (const auto& s : g_slots)
        if (s.connected && s.vidPid == vidPid) found = true;
    ReleaseSRWLockShared(&g_lock);
    return found;
}
