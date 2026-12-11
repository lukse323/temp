// ---------------- sound devices: rebuild the game's sound output only when the default playback device changes ----------------
// Eliminates the 50-140 ms freezes (often a pair ~2.5 s apart) when any sound device comes or goes: a USB camera's
// microphone dropping off the bus and coming back, a pad with a headset jack plugged in, a monitor's HDMI sound turning on.
// FMOD Ex inside the game asks Windows every frame how many playback + recording devices there are (exe+0xe9c270:
// waveOutGetNumDevs + waveInGetNumDevs against the sum it saw last, from System::getNumDrivers exe+0xf37ec0 and
// System::update exe+0xf3d2e0). When the sum changes it marks its driver list stale, and its DirectSound output's update
// (exe+0xf478a0, from System::update on the game's main thread) reads the driver list again, releases its DirectSound
// object, creates a new one and makes its buffers again: no picture meanwhile. The output plays on Windows' default
// playback device, so only a change of that device needs the rebuild; a device that is not the default coming or going
// changed the sum all the same.
// Hook: the two import slots FMOD's check calls, filtered strictly by return address (exe+0xe9c283 / exe+0xe9c28b,
// guarded by the two call instructions at exe+0xe9c27d / exe+0xe9c285): the check is answered with a number that changes
// exactly when Windows reports a new default playback device (IMMNotificationClient::OnDefaultDeviceChanged, render flow,
// console or multimedia role); every other caller of the two functions gets Windows' own answer. If the notification
// cannot be registered, nothing is installed (FMOD keeps its own check).
#include <mmdeviceapi.h>

namespace SoundDeviceFix {

typedef UINT(WINAPI* NumDevsFn)(void);
typedef HRESULT(WINAPI* CoInitializeExFn)(LPVOID, DWORD);
typedef HRESULT(WINAPI* CoCreateInstanceFn)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);

static volatile LONG g_generation = 0;     // default playback device changes so far
static volatile LONG g_changes = 0;
static volatile LONG g_base = -1;          // Windows' sum at the first hooked check (what FMOD saw last: no false change)
static NumDevsFn g_realFirst = nullptr, g_realSecond = nullptr;   // the slots' functions (playback count, recording count)
static void* g_retFirst = nullptr;         // return addresses of FMOD's two calls
static void* g_retSecond = nullptr;
static void** g_slotFirst = nullptr;
static void** g_slotSecond = nullptr;

extern "C" UINT WINAPI HookNumDevsFirst(void) {
    if (_ReturnAddress() == g_retFirst) {
        if (g_base < 0) InterlockedCompareExchange(&g_base, (LONG)(g_realFirst() + g_realSecond()), -1);
        return (UINT)(g_base + g_generation);   // FMOD's sum = this + 0 from the second call
    }
    return g_realFirst();
}
extern "C" UINT WINAPI HookNumDevsSecond(void) {
    if (_ReturnAddress() == g_retSecond) return 0;
    return g_realSecond();
}

class Client : public IMMNotificationClient {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }     // (one static object, never freed)
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && (role == eConsole || role == eMultimedia)) {
            InterlockedIncrement(&g_generation);
            LONG n = InterlockedIncrement(&g_changes);
            if (n <= 20) Log("sound devices: Windows' default playback device changed (%s role): the game's sound output is made again (%ld)",
                             role == eConsole ? "console" : "multimedia", n);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
static Client g_client;

static bool PutSlot(void** slot, void* hook) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// On its own thread (COM's multithreaded apartment, not the game's thread): register for default-device changes, then
// put the two hooks in. The thread ends; the apartment stays (no CoUninitialize), so the notifications keep coming.
static DWORD WINAPI Register(void*) {
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    CoInitializeExFn coInit = ole ? (CoInitializeExFn)GetProcAddress(ole, "CoInitializeEx") : nullptr;
    CoCreateInstanceFn coCreate = ole ? (CoCreateInstanceFn)GetProcAddress(ole, "CoCreateInstance") : nullptr;
    if (!coInit || !coCreate) { Log("sound devices: no ole32, nothing installed"); return 0; }
    HRESULT hr = coInit(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) { Log("sound devices: CoInitializeEx failed (%08lx), nothing installed", (unsigned long)hr); return 0; }
    IMMDeviceEnumerator* en = nullptr;
    hr = coCreate(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator), (void**)&en);
    if (FAILED(hr) || !en) { Log("sound devices: no device enumerator (%08lx), nothing installed", (unsigned long)hr); return 0; }
    hr = en->RegisterEndpointNotificationCallback(&g_client);
    if (FAILED(hr)) { Log("sound devices: notification not registered (%08lx), nothing installed", (unsigned long)hr); en->Release(); return 0; }
    // (the enumerator is kept: releasing it would end the notifications)
    if (!PutSlot(g_slotFirst, (void*)&HookNumDevsFirst) || !PutSlot(g_slotSecond, (void*)&HookNumDevsSecond)) {
        Log("sound devices: VirtualProtect failed, nothing installed");
        return 0;
    }
    Log("sound devices: installed (the game's sound output is made again only when the default playback device changes)");
    return 0;
}

static void Install() {
    if (!Exe::steam && !Exe::xbox) return;
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    // FMOD's check: call [rip+X] (playback or recording count), mov ebx,eax, call [rip+Y], add ebx,eax.
    const UINT32 site = Exe::steam ? 0xe9c27d : 0xe8ecdd;
    static const BYTE steamCode[16] = { 0xFF,0x15,0x35,0x57,0x4E,0x00, 0x8B,0xD8, 0xFF,0x15,0xCD,0x57,0x4E,0x00, 0x03,0xD8 };
    static const BYTE xboxCode[16]  = { 0xFF,0x15,0xED,0xFD,0x4E,0x00, 0x8B,0xD8, 0xFF,0x15,0x05,0xFE,0x4E,0x00, 0x03,0xD8 };
    BYTE* p = base + site;
    if (memcmp(p, Exe::steam ? steamCode : xboxCode, 16) != 0) { Log("sound devices: guard failed, nothing installed"); return; }
    g_slotFirst = (void**)(p + 6 + *(const INT32*)(p + 2));
    g_slotSecond = (void**)(p + 14 + *(const INT32*)(p + 10));
    g_retFirst = p + 6;
    g_retSecond = p + 14;
    HMODULE wm = GetModuleHandleW(L"winmm.dll");
    void* out = wm ? (void*)GetProcAddress(wm, "waveOutGetNumDevs") : nullptr;
    void* in = wm ? (void*)GetProcAddress(wm, "waveInGetNumDevs") : nullptr;
    void* first = *g_slotFirst;
    void* second = *g_slotSecond;
    if (!out || !in || !((first == out && second == in) || (first == in && second == out))) {
        Log("sound devices: the check's import slots hold %p / %p, not winmm's counts (%p / %p): nothing installed", first, second, out, in);
        return;
    }
    g_realFirst = (NumDevsFn)first;
    g_realSecond = (NumDevsFn)second;
    HANDLE t = CreateThread(nullptr, 0, Register, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else Log("sound devices: no thread, nothing installed");
}

}
