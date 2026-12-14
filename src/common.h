#pragma once
#include <windows.h>
#include <xinput.h>

extern wchar_t g_dir[MAX_PATH];   // folder containing this DLL, with trailing backslash

void Log(const char* fmt, ...);

void Pad_Launch();                // starts the SDL thread, never blocks
void Pad_Start();                 // waits briefly for SDL, first call only
bool Pad_GetState(DWORD index, XINPUT_STATE* out);
bool Pad_SetRumble(DWORD index, WORD low, WORD high);
void Pad_Enable(bool enable);
bool Pad_OnSdlThread();
bool Pad_HasDevice(DWORD vidPid); // MAKELONG(vendor, product) of an SDL-handled pad

void Spoof_Install();
