// ---------------- keyboard: prevent held keys from reading as released during key-table refresh ----------------
// The game window runs on its own thread (igWin32WindowThread, exe+0xb6a740). On key, mouse, and focus messages its
// window procedure refreshes the keyboard device's 256-byte key table (device+0x29) in exe+0xb67d40 via:
//     memset(table, 0, 256); GetKeyboardState(table);
// The input polling thread reads that table in exe+0xb69890 (vtable slot at exe+0x16dd298, table at 0x16dd240).
// Any poll landing between memset and GetKeyboardState sees all keys cleared, dropping held movement or jump for one
// poll (more frequently at higher frame/poll rates).
//
// Patch (guarded by the IAT entry at exe+0x13818c8, vtable slot at exe+0x16dd298, and 27 bytes at exe+0xb67db3;
// on the Xbox build their counterparts from xbox_addrs.inc):
//  - redirects the exe's GetKeyboardState IAT entry to RefreshKeyTable, which calls GetKeyboardState into a local
//    256-byte buffer and memcpy's it into device+0x29;
//  - replaces the 5-byte memset call at exe+0xb67dbf with a 5-byte nop so the table is never cleared in place;
//  - wraps the poll vtable slot to count any remaining overlap dropouts without altering game state.
namespace KeyboardFix {

typedef BOOL (WINAPI* GetKeyboardStateFn)(PBYTE);
typedef bool (*PollFn)(void* device);

const int MAX_KEYS = 224;                    // the poll's own local array holds 224 values

static GetKeyboardStateFn realGetKeyboardState = nullptr;
static PollFn realPoll = nullptr;
static BYTE* base = nullptr;
static BYTE* refreshReturn = nullptr;           // (the refresh's return address and the key index table, for the build)
static BYTE* keyIndexTable = nullptr;
static char flagPath[MAX_PATH] = { 0 };
static volatile LONG fixOn = 1;
static volatile LONG refreshSeq = 0;         // odd while a refresh is in progress
static volatile LONG refreshes = 0;
static volatile LONG windowThread = 0;
// poll thread only
static DWORD pollThread = 0;
static LONG polls = 0, pollsDuringRefresh = 0, dropouts = 0;
static LONG reportedOverlap = 0, reportedDropouts = 0;
static ULONGLONG reported = 0;
static bool threadsLogged = false;
static bool countingOk = true;

static BOOL Refresh(PBYTE table) {
    if (!windowThread) InterlockedExchange(&windowThread, (LONG)GetCurrentThreadId());
    InterlockedIncrement(&refreshSeq);
    BOOL ok;
        BYTE fresh[256];
        ok = realGetKeyboardState(fresh);
        if (ok) memcpy(table, fresh, sizeof(fresh));
        else memset(table, 0, 256);
    InterlockedIncrement(&refreshSeq);
    InterlockedIncrement(&refreshes);
    return ok;
}

static BOOL WINAPI RefreshKeyTable(PBYTE table) {
    if ((BYTE*)_ReturnAddress() != refreshReturn) return realGetKeyboardState(table);
    return Refresh(table);
}

// A dropout is a key that the previous poll had down, that this poll stored as up, and
// that the key table still shows down once the refresh this poll ran into has finished.
static void Count(void* device, const float* before, int count, LONG seqBefore) {
    polls++;
    if (!pollThread) pollThread = GetCurrentThreadId();
    LONG window = InterlockedCompareExchange(&windowThread, 0, 0);
    if (!threadsLogged && window) {
        threadsLogged = true;
        Log("keyboard threads: thread %u refreshes the key table, thread %u polls it", (unsigned)window, (unsigned)pollThread);
    }
    LONG seqAfter = InterlockedCompareExchange(&refreshSeq, 0, 0);
    if ((seqBefore & 1) || seqBefore != seqAfter) {
        pollsDuringRefresh++;
        for (int spin = 0; (InterlockedCompareExchange(&refreshSeq, 0, 0) & 1) && spin < 5000; spin++) YieldProcessor();
        __try {
            const BYTE* table = (const BYTE*)device + 0x29;
            const int* keyIndex = (const int*)keyIndexTable;
            bool down[MAX_KEYS] = {};
            for (int vk = 0; vk < 256; vk++) {
                int i = keyIndex[vk];
                if (i >= 0 && i < MAX_KEYS) down[i] = (table[vk] & 0x80) != 0;
            }
            const float* stored = *(float**)(*(BYTE**)((BYTE*)device + 0x18) + 0x20);
            int lost = 0;
            if (*((const BYTE*)device + 0x28)) {                 // window has the focus
                for (int i = 0; i < count; i++)
                    if (before[i] == 1.0f && stored[i] == 0.0f && down[i]) lost++;
            }
            if (lost) {
                dropouts++;
                if (dropouts <= 20 || dropouts % 50 == 0)
                    Log("keyboard dropout #%d: %d held key(s) read as released by one poll (fix %s)",
                        (int)dropouts, lost, fixOn ? "on" : "off");
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            countingOk = false;
            Log("keyboard counting: read fault, counting stopped");
        }
    }
    ULONGLONG now = GetTickCount64();
    if (now - reported >= 30000 && (pollsDuringRefresh != reportedOverlap || dropouts != reportedDropouts)) {
        reported = now; reportedOverlap = pollsDuringRefresh; reportedDropouts = dropouts;
        Log("keyboard: fix %s | refreshes=%d polls=%d polls during a refresh=%d dropouts=%d",
            fixOn ? "on" : "off", (int)refreshes, (int)polls, (int)pollsDuringRefresh, (int)dropouts);
    }
}

static bool Poll(void* device) {
    float before[MAX_KEYS];
    int count = 0;
    LONG seq = InterlockedCompareExchange(&refreshSeq, 0, 0);
    if (countingOk) {
        __try {
            BYTE* state = *(BYTE**)((BYTE*)device + 0x18);
            count = *(int*)(state + 0x10);
            if (count < 0 || count > MAX_KEYS) count = 0;
            memcpy(before, *(float**)(state + 0x20), count * sizeof(float));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            countingOk = false;
            count = 0;
        }
    }
    bool changed = realPoll(device);
    if (count) Count(device, before, count, seq);
    return changed;
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "keyboardfix.on");
    if (GetFileAttributesA(flagPath) == INVALID_FILE_ATTRIBUTES) {
        Log("keyboard fix: keyboardfix.on not present at start, nothing installed");
        return;
    }
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    realGetKeyboardState = user32 ? (GetKeyboardStateFn)GetProcAddress(user32, "GetKeyboardState") : nullptr;
    void** import = (void**)Exe::AtZ(base, 0x13818c8);
    void** pollSlot = (void**)Exe::AtZ(base, 0x16dd298);
    BYTE* site = Exe::AtZ(base, 0xb67db3);
    refreshReturn = Exe::AtZ(base, 0xb67dce);
    keyIndexTable = Exe::AtZ(base, 0x1a16910);
    //   b67db3: xor edx,edx | lea rcx,[rbx+0x29] | mov r8d,0x100 | call memset
    //   b67dc4: lea rcx,[rbx+0x29] | call [GetKeyboardState]
    static const BYTE expected[27] = { 0x33,0xd2, 0x48,0x8d,0x4b,0x29, 0x41,0xb8,0x00,0x01,0x00,0x00,
        0xe8,0xd2,0x68,0x79,0x00, 0x48,0x8d,0x4b,0x29, 0xff,0x15,0xfa,0x9a,0x81,0x00 };
    // (Xbox build: the same at exe+0xb3f0e4 with rdi for rbx (4f for 4b), its own memset distance, the call through its
    // import slot exe+0x137e938; the return address exe+0xb3f0ff; the poll at slot exe+0x16fa510)
    bool siteOk;
    if (Exe::steam) siteOk = memcmp(site, expected, sizeof(expected)) == 0;
    else {
        BYTE x[27];
        memcpy(x, expected, sizeof(x));
        x[4] = x[19] = 0x4f;
        siteOk = memcmp(site, x, 12) == 0 && site[12] == 0xe8 && memcmp(site + 17, x + 17, 6) == 0 &&
                 site + 27 + *(INT32*)(site + 23) == (BYTE*)import && site + 27 == refreshReturn;
    }
    if (!realGetKeyboardState || *import != (void*)realGetKeyboardState ||
        *pollSlot != (void*)Exe::AtZ(base, 0xb69890) || !siteOk) {
        Log("keyboard fix: guard failed, nothing installed");
        return;
    }
    realPoll = (PollFn)Exe::AtZ(base, 0xb69890);
    DWORD old = 0, discarded = 0;
    // The import goes first: while only it is redirected, the game's memset still runs
    // and RefreshKeyTable behaves like the original call.
    if (!VirtualProtect(import, sizeof(void*), PAGE_READWRITE, &old)) {
        Log("keyboard fix: import protection failed, nothing installed");
        return;
    }
    *import = (void*)&RefreshKeyTable;
    VirtualProtect(import, sizeof(void*), old, &discarded);
    BYTE* call = site + 12;
    if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old)) {
        if (VirtualProtect(import, sizeof(void*), PAGE_READWRITE, &old)) {
            *import = (void*)realGetKeyboardState;
            VirtualProtect(import, sizeof(void*), old, &discarded);
        }
        Log("keyboard fix: code protection failed, import restored, nothing installed");
        return;
    }
    static const BYTE nop5[5] = { 0x0f, 0x1f, 0x44, 0x00, 0x00 };
    memcpy(call, nop5, sizeof(nop5));
    VirtualProtect(call, 5, old, &discarded);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    bool counting = false;
    if (VirtualProtect(pollSlot, sizeof(void*), PAGE_READWRITE, &old)) {
        *pollSlot = (void*)&Poll;
        VirtualProtect(pollSlot, sizeof(void*), old, &discarded);
        counting = true;
    }
    Log("keyboard fix: installed (zeroing call removed, key table refresh redirected, poll counting=%d); "
        "delete keyboardfix.on to compare with the game's own refresh", counting ? 1 : 0);
}

}  // namespace KeyboardFix
