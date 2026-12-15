#pragma once
#include <windows.h>
#include <xinput.h>

extern wchar_t g_dir[MAX_PATH];   // folder containing this DLL, with trailing backslash

void Log(const char* fmt, ...);

// Single ini setting: LogLevel. Each level includes everything below it.
enum LogLevel {
    LOG_OFF   = 0,   // no log file
    LOG_INFO  = 1,   // startup, config, hooks, device changes, errors; SDL warnings and errors
    LOG_DEBUG = 2,   // + controller input, rumble, XInput call counts, SDL input detail
    LOG_TRACE = 3,   // + everything SDL can say
};
extern int g_logLevel;

// Logs `g` when its buttons, triggers or stick directions differ from `lastKey`.
void LogGamepad(const char* who, DWORD slot, const XINPUT_GAMEPAD& g, DWORD& lastKey);

void Proxy_Tick();                // called by the SDL thread: import redirect and call counts

void Pad_Launch();                // starts the SDL thread, never blocks
void Pad_Start();                 // waits briefly for SDL, first call only
bool Pad_GetState(DWORD index, XINPUT_STATE* out);
bool Pad_SetRumble(DWORD index, WORD low, WORD high);
void Pad_Enable(bool enable);
bool Pad_OnSdlThread();
bool Pad_HasDevice(DWORD vidPid); // MAKELONG(vendor, product) of an SDL-handled pad

void Spoof_Install();
