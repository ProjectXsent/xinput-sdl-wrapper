// Games like DMC5 only polls XInput for a controller after its own "is this an XInput
// device?" test passes. For each DirectInput game controller it asks WMI for the
// Win32_PNPEntity device IDs and looks for one containing "IG_" with the same
// VID/PID. That is why non-Xbox pads never reach XInput.
//
// Here, only while the game is examining a controller that SDL handles, that WMI
// query is answered with a matching "IG_" ID. DirectInput8Create and
// CoCreateInstance are hooked with MinHook; no game code is modified.
#define DIRECTINPUT_VERSION 0x0800
#include "common.h"
#include <dinput.h>
#include <wbemidl.h>
#include <MinHook.h>
#include <cstdio>
#include <cstring>
#include <new>

namespace {

// VID/PID of the controller currently inside the game's enumeration callback.
thread_local DWORD t_vidPid = 0;

// ---- Fake WMI: just the calls the game makes ----
// Each object is a pointer to a table of methods; unused slots are never called.

struct FakeObj { void* const* vtbl; };
thread_local bool t_listed = false;

HRESULT STDMETHODCALLTYPE QueryNone(FakeObj*, REFIID, void** out) { if (out) *out = nullptr; return E_NOINTERFACE; }
ULONG STDMETHODCALLTYPE RefNoop(FakeObj*) { return 1; }

HRESULT STDMETHODCALLTYPE EntityGet(FakeObj*, LPCWSTR, LONG, VARIANT* value, CIMTYPE*, LONG*)
{
    wchar_t id[64];
    swprintf(id, 64, L"HID\\VID_%04X&PID_%04X&IG_00", LOWORD(t_vidPid), HIWORD(t_vidPid));
    value->vt = VT_BSTR;
    value->bstrVal = SysAllocString(id);
    return value->bstrVal ? S_OK : E_OUTOFMEMORY;
}

void* const kEntityVtbl[] = { (void*)QueryNone, (void*)RefNoop, (void*)RefNoop, nullptr, (void*)EntityGet };
FakeObj g_entity{kEntityVtbl};

HRESULT STDMETHODCALLTYPE EnumNext(FakeObj*, LONG, ULONG count, IWbemClassObject** out, ULONG* returned)
{
    if (!count || !out || !returned) return E_INVALIDARG;
    *returned = 0;
    if (t_listed) return WBEM_S_FALSE;
    t_listed = true;
    out[0] = (IWbemClassObject*)&g_entity;
    *returned = 1;
    return WBEM_S_FALSE;   // fewer than requested
}

void* const kEnumVtbl[] = { (void*)QueryNone, (void*)RefNoop, (void*)RefNoop, nullptr, (void*)EnumNext };
FakeObj g_enum{kEnumVtbl};

HRESULT STDMETHODCALLTYPE CreateInstanceEnum(FakeObj*, BSTR, LONG, IWbemContext*, IEnumWbemClassObject** out)
{
    t_listed = false;
    *out = (IEnumWbemClassObject*)&g_enum;
    return S_OK;
}

// IWbemServices: CreateInstanceEnum is slot 18.
void* const kServicesVtbl[] = {
    (void*)QueryNone, (void*)RefNoop, (void*)RefNoop,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    (void*)CreateInstanceEnum };
FakeObj g_services{kServicesVtbl};

HRESULT STDMETHODCALLTYPE ConnectServer(FakeObj*, BSTR, BSTR, BSTR, BSTR, LONG, BSTR,
                                        IWbemContext*, IWbemServices** out)
{
    *out = (IWbemServices*)&g_services;
    return S_OK;
}

// IWbemLocator: ConnectServer is slot 3.
void* const kLocatorVtbl[] = { (void*)QueryNone, (void*)RefNoop, (void*)RefNoop, (void*)ConnectServer };
FakeObj g_locator{kLocatorVtbl};

const GUID kClsidWbemLocator =
    { 0x4590f811, 0x1d3a, 0x11d0, { 0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 } };

using CoCreate_t = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
CoCreate_t oCoCreate;

HRESULT WINAPI hkCoCreate(REFCLSID clsid, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID* out)
{
    if (t_vidPid && out && IsEqualGUID(clsid, kClsidWbemLocator)) {
        Log("Presenting %04x:%04x to the game as an XInput device", LOWORD(t_vidPid), HIWORD(t_vidPid));
        *out = &g_locator;
        return S_OK;
    }
    return oCoCreate(clsid, outer, ctx, iid, out);
}

// ---- DirectInput: note which controller the game is looking at ----

// After a replug the game can ask about a pad before SDL has reopened it, so
// give SDL a moment. The answer the game gets now is the one it keeps.
bool WaitForPad(DWORD vidPid)
{
    static thread_local DWORD gaveUpOn = 0;
    static thread_local ULONGLONG gaveUpAt = 0;
    if (Pad_HasDevice(vidPid)) return true;
    // Do not stall every enumeration for a device SDL does not handle.
    if (gaveUpOn == vidPid && GetTickCount64() - gaveUpAt < 5000) return false;
    const ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < 2000) {
        Sleep(20);
        if (Pad_HasDevice(vidPid)) return true;
    }
    gaveUpOn = vidPid;
    gaveUpAt = GetTickCount64();
    return false;
}

struct EnumCtx { LPDIENUMDEVICESCALLBACKW cb; void* ref; };

BOOL CALLBACK EnumFilter(LPCDIDEVICEINSTANCEW inst, LPVOID ref)
{
    auto c = (EnumCtx*)ref;
    const DWORD t = GET_DIDEVICE_TYPE(inst->dwDevType);
    const bool controller = t != DI8DEVTYPE_MOUSE && t != DI8DEVTYPE_KEYBOARD &&
                            t != DI8DEVTYPE_DEVICE && t != DI8DEVTYPE_SCREENPOINTER;
    const DWORD previous = t_vidPid;
    if (controller) {
        const DWORD id = inst->guidProduct.Data1;
        const bool known = WaitForPad(id);
        Log("Game is examining %04x:%04x, handled by SDL=%d", LOWORD(id), HIWORD(id), known);
        if (known) t_vidPid = id;
    }
    const BOOL result = c->cb(inst, c->ref);
    t_vidPid = previous;
    return result;
}

class DInputProxy final : public IDirectInput8W {
    IDirectInput8W* real;
    LONG refs = 1;
public:
    explicit DInputProxy(IDirectInput8W* r) : real(r) {}

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirectInput8W)) {
            *out = this; AddRef(); return S_OK;
        }
        return real->QueryInterface(iid, out);
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG n = InterlockedDecrement(&refs);
        if (!n) { real->Release(); delete this; }
        return n;
    }
    STDMETHODIMP CreateDevice(REFGUID g, LPDIRECTINPUTDEVICE8W* d, LPUNKNOWN u) override {
        return real->CreateDevice(g, d, u);
    }
    STDMETHODIMP EnumDevices(DWORD type, LPDIENUMDEVICESCALLBACKW cb, LPVOID ref, DWORD flags) override {
        if (!cb) return DIERR_INVALIDPARAM;
        Pad_Start();   // make sure SDL has listed the pads before the game asks
        EnumCtx c{cb, ref};
        return real->EnumDevices(type, EnumFilter, &c, flags);
    }
    STDMETHODIMP GetDeviceStatus(REFGUID g) override { return real->GetDeviceStatus(g); }
    STDMETHODIMP RunControlPanel(HWND w, DWORD f) override { return real->RunControlPanel(w, f); }
    STDMETHODIMP Initialize(HINSTANCE h, DWORD v) override { return real->Initialize(h, v); }
    STDMETHODIMP FindDevice(REFGUID g, LPCWSTR n, LPGUID out) override {
        return real->FindDevice(g, n, out);
    }
    STDMETHODIMP EnumDevicesBySemantics(LPCWSTR user, LPDIACTIONFORMATW fmt,
            LPDIENUMDEVICESBYSEMANTICSCBW cb, LPVOID ref, DWORD flags) override {
        return real->EnumDevicesBySemantics(user, fmt, cb, ref, flags);
    }
    STDMETHODIMP ConfigureDevices(LPDICONFIGUREDEVICESCALLBACK cb, LPDICONFIGUREDEVICESPARAMSW p,
                                  DWORD flags, LPVOID ref) override {
        return real->ConfigureDevices(cb, p, flags, ref);
    }
};

using DI8Create_t = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
DI8Create_t oDI8Create;

HRESULT WINAPI hkDI8Create(HINSTANCE h, DWORD ver, REFIID iid, LPVOID* out, LPUNKNOWN outer)
{
    const HRESULT hr = oDI8Create(h, ver, iid, out, outer);
    // The hook also sees SDL's own DirectInput calls; those must stay unwrapped,
    // or SDL would wait on itself while listing controllers.
    if (!Pad_OnSdlThread() && SUCCEEDED(hr) && out && *out && IsEqualGUID(iid, IID_IDirectInput8W))
        if (auto* p = new (std::nothrow) DInputProxy((IDirectInput8W*)*out))
            *out = static_cast<IDirectInput8W*>(p);
    return hr;
}

// ---- Hooking ----

bool Hook(LPCWSTR dll, const char* func, void* detour, void** original)
{
    MH_STATUS status = MH_CreateHookApi(dll, func, detour, original);
    if (status == MH_OK) {
        // MH_CreateHookApi does not return the target, so look it up to enable it.
        status = MH_EnableHook((LPVOID)GetProcAddress(GetModuleHandleW(dll), func));
    }
    if (status != MH_OK) Log("Hooking %s failed: %s", func, MH_StatusToString(status));
    return status == MH_OK;
}

} // namespace

void Spoof_Install()
{
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        Log("MH_Initialize failed: %s", MH_StatusToString(init));
        return;
    }
    const bool di = Hook(L"dinput8", "DirectInput8Create", (void*)hkDI8Create, (void**)&oDI8Create);
    const bool co = Hook(L"ole32", "CoCreateInstance", (void*)hkCoCreate, (void**)&oCoCreate);
    Log("Hooks: DirectInput=%d CoCreateInstance=%d", di, co);
}
