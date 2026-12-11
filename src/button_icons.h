// ---------------- button icons: a pad's type asked of Steam until Steam answers ----------------
// A request: the game sometimes shows Xbox button icons with a PlayStation pad (most often on a first launch; launching
// again a few times gives the PlayStation icons).
// The unmodified game's input update (exe+0xb69450, slot 0xb0 of the input device manager's vtable exe+0x16dcca0) adds
// an XInput pad (slot 0..3; Steam Input hands a PlayStation pad to the game as one) the first time XInputGetState
// answers for its slot, and only then asks Steam what pad it is: ISteamController (SteamController006, the Steam
// context's +0x60) GetConnectedControllers (exe+0xb696e1), and for the handle at the slot's index GetInputTypeForHandle
// (exe+0xb69780), kept in the device (+0x28; 5 = PS4 -> PlayStation icons, exe+0xb67550). When Steam has not listed its
// controllers yet (GetConnectedControllers gives 0, as in the first moments of a launch) the game skips the question
// (exe+0xb69755: the slot's index not below the count) and the device keeps the type it was made with (Xbox icons)
// until the pad is removed: the game never asks again.
// Fix: after each input update, an XInput pad that Steam had not named when the game asked is asked again the game's
// own way (the handle at its slot's index, GetInputTypeForHandle), at most every 100 ms, until Steam names it (then left
// alone; given up after 60 s). The type written is Steam's own answer: the one a launch where Steam was ready in time
// gets. A pad Steam had named in time is never touched. Steam build only (the Xbox build has no Steam).
namespace ButtonIcons {

typedef UINT64 (*PollFn)(void* manager);
typedef void* (__cdecl *ContextInitFn)(void* context);
typedef int (*ConnectedFn)(void* controller, UINT64* handles);
typedef int (*InputTypeFn)(void* controller, UINT64 handle);

static const int kMaxHandles = 16;                  // STEAM_CONTROLLER_MAX_COUNT
static const int kMaxPads = 8;
static const ULONGLONG kEvery = 100, kGiveUp = 60000;

static PollFn real = nullptr;
static ContextInitFn contextInit = nullptr;
static void* steamContext = nullptr;                // the game's own (exe+0x1a144b0)

struct Pad { void* device; int id, slot; bool done; ULONGLONG first, last; };
static Pad pads[kMaxPads];
static int padCount = 0;
static int told = 0;

static const char* Name(int type) {
    switch (type) {
    case 0: return "unknown (Xbox icons)";
    case 1: return "a Steam Controller";
    case 2: return "an Xbox 360 pad";
    case 3: return "an Xbox One pad";
    case 4: return "an XInput pad";
    case 5: return "a PlayStation 4 pad";
    default: return "another pad";
    }
}

static void* Controller() {
    void** ctx = (void**)contextInit(steamContext);
    return ctx ? ctx[0x60 / 8] : nullptr;
}

// Steam's type for the handle at `slot`'s index, the game's way; 0 when Steam has not listed that many yet.
static int SteamType(void* controller, int slot) {
    UINT64 handles[kMaxHandles] = {};
    void** vt = *(void***)controller;
    int n = ((ConnectedFn)vt[0x18 / 8])(controller, handles);
    if (slot < 0 || slot >= n || slot >= kMaxHandles || !handles[slot]) return 0;
    return ((InputTypeFn)vt[0xf0 / 8])(controller, handles[slot]);
}

static void Settle(void* manager) {
    BYTE* list = *(BYTE**)((BYTE*)manager + 0x18);
    if (!list) return;
    const int n = *(int*)(list + 0x10);
    BYTE** devices = *(BYTE***)(list + 0x20);
    Pad now[kMaxPads];
    int count = 0;
    void* controller = nullptr;
    bool asked = false;
    const ULONGLONG tick = GetTickCount64();
    for (int i = 0; i < n && devices && count < kMaxPads; i++) {
        BYTE* d = devices[i];
        if (!d) continue;
        const int slot = *(int*)(d + 0x68);
        if (slot < 0) continue;                         // (a DirectInput pad: no Steam type)
        const int id = *(int*)(d + 0x10);
        Pad p = { d, id, slot, false, tick, 0 };
        bool known = false;
        for (int k = 0; k < padCount; k++)
            if (pads[k].device == d && pads[k].id == id && pads[k].slot == slot) { p = pads[k]; known = true; break; }
        if (!known) {
            // Added by this update: did Steam name it when the game asked? (the same moment: no RunFrame between; a pad
            // added before this was installed and named since gets Steam's answer here)
            if (!asked) { controller = Controller(); asked = true; }
            const int type = controller ? SteamType(controller, slot) : 0;
            const int had = *(int*)(d + 0x28);
            p.done = type != 0;
            p.last = tick;
            if (p.done && had != type) *(int*)(d + 0x28) = type;
            if (told < 16) {
                told++;
                if (!p.done) Log("button icons: a pad in XInput slot %d: Steam had not named it yet when the game asked (the game keeps %s): asked again until Steam does", slot, Name(had));
                else if (had == type) Log("button icons: a pad in XInput slot %d: Steam had named it when the game asked: %s", slot, Name(type));
                else Log("button icons: a pad in XInput slot %d (there before this was installed): Steam names it %s, the game had %s", slot, Name(type), Name(had));
            }
        } else if (!p.done && tick - p.last >= kEvery) {
            p.last = tick;
            if (!asked) { controller = Controller(); asked = true; }
            const int type = controller ? SteamType(controller, slot) : 0;
            if (type != 0) {
                const int had = *(int*)(d + 0x28);
                if (had != type) *(int*)(d + 0x28) = type;
                p.done = true;
                if (told < 16) {
                    told++;
                    Log("button icons: the pad in XInput slot %d: Steam names it now, %.1f s after the game added it: %s%s", slot,
                        (tick - p.first) / 1000.0, Name(type), had != type ? "" : " (as the game had it)");
                }
            } else if (tick - p.first >= kGiveUp) {
                p.done = true;
                if (told < 16) { told++; Log("button icons: the pad in XInput slot %d: Steam did not name it in %u s: left as the game has it", slot, (unsigned)(kGiveUp / 1000)); }
            }
        }
        now[count++] = p;
    }
    for (int k = 0; k < count; k++) pads[k] = now[k];
    padCount = count;
}

static UINT64 Detour(void* manager) {
    UINT64 r = real(manager);
    __try {
        Settle(manager);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return r;
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    if (!Exe::steam) {
        Log("button icons: the Xbox build has no Steam pad types, nothing installed");
        return;
    }
    char flagPath[MAX_PATH];
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "buttonicons.on");
    if (GetFileAttributesA(flagPath) == INVALID_FILE_ATTRIBUTES) {
        Log("button icons: buttonicons.on not present at start, nothing installed");
        return;
    }
    // The update in the manager's vtable; in it: lea rcx,[context] | call [SteamInternal_ContextInit] | mov r13,[rax+0x60]
    // (b69698), call [rax+0x18] (GetConnectedControllers, b696e1), mov [rbx+0x68],ebp (the slot, b6974d),
    // call [rax+0xf0] | mov [rbx+0x28],eax (the type, b69780).
    BYTE** slotAt = (BYTE**)(base + 0x16dcd50);
    BYTE* ctxLea = base + 0xb69698;
    BYTE* ctxCall = base + 0xb696a2;
    static const BYTE r13Code[4] = { 0x4C,0x8B,0x68,0x60 };
    static const BYTE connectedCode[3] = { 0xFF,0x50,0x18 };
    static const BYTE slotCode[3] = { 0x89,0x6B,0x68 };
    static const BYTE typeCode[9] = { 0xFF,0x90,0xF0,0x00,0x00,0x00, 0x89,0x43,0x28 };
    bool ok = *slotAt == base + 0xb69450
        && ctxLea[0] == 0x48 && ctxLea[1] == 0x8D && ctxLea[2] == 0x0D && ctxLea + 7 + *(INT32*)(ctxLea + 3) == base + 0x1a144b0
        && ctxCall[0] == 0xFF && ctxCall[1] == 0x15 && ctxCall + 6 + *(INT32*)(ctxCall + 2) == base + 0x1382238
        && memcmp(base + 0xb696a8, r13Code, 4) == 0 && memcmp(base + 0xb696e1, connectedCode, 3) == 0
        && memcmp(base + 0xb6974d, slotCode, 3) == 0 && memcmp(base + 0xb69780, typeCode, 9) == 0;
    if (!ok) {
        Log("button icons: guard failed, nothing installed");
        return;
    }
    contextInit = *(ContextInitFn*)(base + 0x1382238);   // (the exe's import of SteamInternal_ContextInit)
    steamContext = base + 0x1a144b0;
    if (!contextInit) {
        Log("button icons: no SteamInternal_ContextInit import, nothing installed");
        return;
    }
    DWORD old, disc;
    if (!VirtualProtect(slotAt, sizeof(void*), PAGE_READWRITE, &old)) {
        Log("button icons: VirtualProtect failed, nothing installed");
        return;
    }
    real = (PollFn)*slotAt;
    *slotAt = (BYTE*)Detour;
    VirtualProtect(slotAt, sizeof(void*), old, &disc);
    Log("button icons: installed (an XInput pad Steam had not named when the game asked is asked again until Steam does)");
}

}  // namespace ButtonIcons
