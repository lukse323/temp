// ---------------- controller device polling: scan HID devices only on arrival/removal ----------------
// Eliminates periodic hitches caused by DirectInput enumerating all HID devices 10 times per second (which contends
// with game input reads when certain USB audio/HID devices are attached).
// At input initialization (0xb6783b), the game spawns a polling thread (entry 0xb62fe0, priority 0x80) that calls
// IDirectInput8A::EnumDevices(DI8DEVCLASS_GAMECTRL, 0xb62c30, lists, DIEDFL_ATTACHEDONLY) at 0xb630ba, merges results,
// and sleeps 0.1 s (float at 0x13a6434). The callback (0xb62c30) only reconciles the returned device list (skipping
// known devices, classifying new ones via 0xb63240/0xb63160, and calling GetDeviceStatus on known DirectInput devices),
// so a fresh OS scan is only needed when a HID interface arrives or is removed.
// Hook: detours IDirectInput8A::EnumDevices (vtable slot 4), filtering strictly by return address (exe+0xb630bd,
// guarded by the instructions at 0xb630a5 and 0xb630b2). Performs a real scan on the first poll and for 3 s after any
// CM_Register_Notification GUID_DEVINTERFACE_HID arrival/removal event; otherwise replays the cached DIDEVICEINSTANCEA
// entries to the game's callback in order. Falls back to real scans if notification registration fails.
#include <cfgmgr32.h>

namespace DevicePoll {

typedef BOOL (CALLBACK *EnumCallback)(const void* instance, void* ref);
typedef HRESULT (STDMETHODCALLTYPE *EnumDevicesFn)(void* self, DWORD devType, EnumCallback cb, void* ref, DWORD flags);
typedef HRESULT (WINAPI *CreateFn)(HINSTANCE, DWORD, REFIID, void**, void*);
typedef CONFIGRET (WINAPI *RegisterFn)(PCM_NOTIFY_FILTER, PVOID, PCM_NOTIFY_CALLBACK, PHCMNOTIFICATION);

static const GUID kIidDirectInput8A = { 0xbf798030, 0x483a, 0x4da2, { 0xaa, 0x99, 0x5d, 0x64, 0xed, 0x36, 0x97, 0x00 } };
static const GUID kHidInterface = { 0x4d1e55b2, 0xf16f, 0x11cf, { 0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };
static const ULONGLONG kRealAfterChange = 3000;     // ms of real walks after a device came or went
static const int kMaxDevices = 64, kInstanceMax = 0x244;   // (DIDEVICEINSTANCEA: 580 bytes)

static EnumDevicesFn real = nullptr;
static BYTE* pollReturn = nullptr;                  // where the poll thread's EnumDevices call returns to
static bool fix = false;
static bool notified = false;
static HCMNOTIFICATION notification = nullptr;
static volatile LONG changes = 0;
static volatile LONGLONG lastChange = 0;

// The poll thread's own (one thread calls from pollReturn).
static BYTE cache[kMaxDevices][kInstanceMax];
static int cacheCount = 0;
static bool cacheValid = false, cacheFull = false;
static LONG cacheChanges = 0;
static EnumCallback gameCallback = nullptr;
static int walkCount = 0;
static LONG realWalks = 0, replays = 0, minuteReal = 0, minuteReplays = 0, minutesTold = 0;
static double minuteLongest = 0.0, minuteTotal = 0.0;
static ULONGLONG minuteStart = 0;

static DWORD CALLBACK OnDevice(HCMNOTIFICATION, PVOID, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA, DWORD) {
    if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL || action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {
        InterlockedExchange64(&lastChange, (LONGLONG)GetTickCount64());
        LONG n = InterlockedIncrement(&changes);
        if (n <= 40) Log("device poll: a HID device %s (%d): real walks for %u ms", action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL ? "came" : "went", (int)n, (unsigned)kRealAfterChange);
    }
    return ERROR_SUCCESS;
}

// The real walk's callback: each instance kept, then handed to the game's.
static BOOL CALLBACK Keep(const void* instance, void* ref) {
    DWORD size = *(const DWORD*)instance;
    if (cacheCount < kMaxDevices && size >= 8 && size <= kInstanceMax) {
        memcpy(cache[cacheCount], instance, size);
        cacheCount++;
    } else {
        cacheFull = true;
    }
    walkCount++;
    return gameCallback(instance, ref);
}

static void Minute(double ms, bool wasReal) {
    ULONGLONG now = GetTickCount64();
    if (!minuteStart) minuteStart = now;
    if (wasReal) { minuteReal++; minuteTotal += ms; if (ms > minuteLongest) minuteLongest = ms; } else minuteReplays++;
    if (now - minuteStart >= 60000) {
        if (minutesTold < 30) {
            minutesTold++;
            Log("device poll: the last minute: %d real walks (%.2f ms on average, the longest %.2f ms), %d replays of the last walk (%d devices)",
                (int)minuteReal, minuteReal ? minuteTotal / minuteReal : 0.0, minuteLongest, (int)minuteReplays, cacheCount);
        }
        minuteStart = now; minuteReal = minuteReplays = 0; minuteLongest = minuteTotal = 0.0;
    }
}

static HRESULT STDMETHODCALLTYPE Detour(void* self, DWORD devType, EnumCallback cb, void* ref, DWORD flags) {
    BYTE* from = (BYTE*)_ReturnAddress();
    if (from != pollReturn || !cb) return real(self, devType, cb, ref, flags);
    LARGE_INTEGER a, b, f;
    LONG now = changes;
    bool recent = (ULONGLONG)GetTickCount64() - (ULONGLONG)lastChange < kRealAfterChange;
    if (!notified || !cacheValid || cacheFull || now != cacheChanges || recent || cb != gameCallback) {
        gameCallback = cb;
        cacheCount = 0;
        cacheFull = false;
        walkCount = 0;
        QueryPerformanceCounter(&a);
        HRESULT hr = real(self, devType, Keep, ref, flags);
        QueryPerformanceCounter(&b);
        QueryPerformanceFrequency(&f);
        double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
        cacheValid = SUCCEEDED(hr) && !cacheFull;
        cacheChanges = now;
        LONG n = InterlockedIncrement(&realWalks);
        if (n <= 5 || (n <= 200 && (recent || now != 0)))
            Log("device poll: a real walk (%d): %d devices, %.2f ms%s", (int)n, walkCount, ms, cacheValid ? "" : " (not kept)");
        Minute(ms, true);
        return hr;
    }
    for (int i = 0; i < cacheCount; i++)            // (the game's callback returns DIENUM_CONTINUE: 1)
        if (cb(cache[i], ref) == 0) break;
    InterlockedIncrement(&replays);
    Minute(0.0, false);
    return S_OK;
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    char flagPath[MAX_PATH];
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "devicepoll.on");
    fix = GetFileAttributesA(flagPath) != INVALID_FILE_ATTRIBUTES;
    if (!fix) {
        Log("device poll: devicepoll.on not present at start, nothing installed");
        return;
    }
    // mov edx, 4 (DI8DEVCLASS_GAMECTRL) ... mov dword ptr [rsp+0x20], 1 (DIEDFL_ATTACHEDONLY) | call qword ptr [rax+0x20]
    static const BYTE classCode[5] = { 0xba,0x04,0x00,0x00,0x00 };
    static const BYTE callCode[11] = { 0xc7,0x44,0x24,0x20,0x01,0x00,0x00,0x00, 0xff,0x50,0x20 };
    BYTE* classSite = Exe::At(base, 0xb630a5);
    BYTE* callSite = Exe::At(base, 0xb630b2);
    if (!classSite || !callSite || memcmp(classSite, classCode, 5) != 0 || memcmp(callSite, callCode, 11) != 0
        || Exe::At(base, 0xb630bd) != callSite + 11) {
        Log("device poll: guard failed, nothing installed");
        return;
    }
    pollReturn = callSite + 11;
    HMODULE dinput = GetModuleHandleW(L"dinput8.dll");
    if (!dinput) dinput = LoadLibraryW(L"dinput8.dll");
    CreateFn create = dinput ? (CreateFn)GetProcAddress(dinput, "DirectInput8Create") : nullptr;
    void* object = nullptr;
    if (!create || FAILED(create(GetModuleHandleW(nullptr), 0x0800, kIidDirectInput8A, &object, nullptr)) || !object) {
        Log("device poll: no IDirectInput8A to find EnumDevices, nothing installed");
        return;
    }
    void* target = (*(void***)object)[4];             // IDirectInput8A::EnumDevices
    ((IUnknown*)object)->Release();
    if (fix) {
        HMODULE cfg = LoadLibraryW(L"cfgmgr32.dll");
        RegisterFn reg = cfg ? (RegisterFn)GetProcAddress(cfg, "CM_Register_Notification") : nullptr;
        CM_NOTIFY_FILTER filter = {};
        filter.cbSize = sizeof(filter);
        filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
        filter.u.DeviceInterface.ClassGuid = kHidInterface;
        CONFIGRET r = reg ? reg(&filter, nullptr, OnDevice, &notification) : CR_FAILURE;
        notified = r == CR_SUCCESS;
        if (!notified) Log("device poll: CM_Register_Notification failed (%u): every poll walks for real, as the game does", (unsigned)r);
    }
    if (!DetourOn(target, (void*)Detour, (void**)&real, "IDirectInput8A::EnumDevices (the controller poll)")) return;
    Log("device poll: installed (%s); the poll's call returns to exe+%x", fix ? "the walk only after a HID device came or went" : "measure only: every walk real, timed",
        (unsigned)(pollReturn - base));
}

}  // namespace DevicePoll
