// ---------------- clear stale sound-override freeze at map start ----------------
// Fixes missing level reverb after restarting or quitting during a death animation.
// Crash_DamageManager starts a death minigame whose CMinigameData has _freezeCurrentSoundSettings (+0x37) set.
// 0x77db50 sets CGameSound::_freezeCurrentOverrideSettings (+0xb8) to 1, deferring CDSPOverrideComponent updates
// (_dspOverrideEntities +0x28, _dspOverridesDirty +0x30) until the minigame stops on respawn (0x779750, 0x77992a).
// Because CGameSound persists across map loads, triggering a restart, quit, or Game Over continue before respawn
// skips the minigame stop and leaves +0xb8 set on the next map, suppressing reverb until the next respawn.
// Patch: replaces the 8-byte sequence at exe+0x30de96 (where the game sets _isBetweenMaps +0x10 = 0 and
// _gameSoundOn +0x20 = 1 before loading map entities/scripts) with a call to a near stub that performs both writes,
// invokes SeedPin::AtMapStart(), and clears +0xb8 if still set. Guarded by the 9 bytes at exe+0x30de96.
namespace SoundFreeze {

static LONG cleared = 0;
static volatile LONG mapStarts = 0;             // incremented at every map start (including restarts)

// Performs the two original CGameSound writes, notifies SeedPin, and clears a stale freeze flag. `sound` is rax.
static void AtMapStart(BYTE* sound) {
    InterlockedIncrement(&mapStarts);
    SeedPin::AtMapStart();                      // reset gameplay and AI RNG state before map entities/scripts load
    sound[0x10] = 0;                            // _isBetweenMaps
    sound[0x20] = 1;                            // _gameSoundOn
    if (sound[0xb8]) {
        sound[0xb8] = 0;                        // _freezeCurrentOverrideSettings
        LONG n = InterlockedIncrement(&cleared);
        if (n <= 20) Log("sound freeze: the map before left it on (a load during a death): put off at this map's start (%d)", (int)n);
    }
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    char flagPath[MAX_PATH];
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "soundfreeze.on");
    if (GetFileAttributesA(flagPath) == INVALID_FILE_ATTRIBUTES) {
        Log("sound freeze: soundfreeze.on not present at start, nothing installed");
        return;
    }
    // mov byte ptr [rax+0x10], 0 | mov byte ptr [rax+0x20], 1 | call ...
    static const BYTE siteCode[9] = { 0xc6,0x40,0x10,0x00, 0xc6,0x40,0x20,0x01, 0xe8 };
    BYTE* site = Exe::At(base, 0x30de96);                // (Xbox build: exe+0x2335f1, the same 9 bytes)
    if (!site || memcmp(site, siteCode, sizeof(siteCode)) != 0) {
        Log("sound freeze: guard failed, nothing installed");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 delta = 0x1000000; delta < 0x70000000 && !stub; delta += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("sound freeze: no stub allocation, nothing installed"); return; }
    // The stub keeps every volatile register the game's code might hold (a call follows the site, so none is
    // live across it but its arguments) and hands rax to AtMapStart. Entered with rsp 8 past a 16 boundary: seven
    // pushes and 0x20 of shadow space leave it aligned for the call.
    BYTE* p = stub;
    *p++ = 0x50; *p++ = 0x51; *p++ = 0x52;                              // push rax, rcx, rdx
    *p++ = 0x41; *p++ = 0x50; *p++ = 0x41; *p++ = 0x51;                 // push r8, r9
    *p++ = 0x41; *p++ = 0x52; *p++ = 0x41; *p++ = 0x53;                 // push r10, r11
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xEC; *p++ = 0x20;                 // sub rsp, 0x20
    *p++ = 0x48; *p++ = 0x89; *p++ = 0xC1;                              // mov rcx, rax
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)&AtMapStart; p += 8; // mov rax, AtMapStart
    *p++ = 0xFF; *p++ = 0xD0;                                           // call rax
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xC4; *p++ = 0x20;                 // add rsp, 0x20
    *p++ = 0x41; *p++ = 0x5B; *p++ = 0x41; *p++ = 0x5A;                 // pop r11, r10
    *p++ = 0x41; *p++ = 0x59; *p++ = 0x41; *p++ = 0x58;                 // pop r9, r8
    *p++ = 0x5A; *p++ = 0x59; *p++ = 0x58;                              // pop rdx, rcx, rax
    *p++ = 0xC3;                                                        // ret
    INT64 distance = stub - (site + 5);
    DWORD old = 0;
    if (distance != (INT32)distance || !VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &old)) {
        Log("sound freeze: the site could not be written, nothing installed");
        return;
    }
    site[0] = 0xE8; *(INT32*)(site + 1) = (INT32)distance;              // call stub
    site[5] = 0x0F; site[6] = 0x1F; site[7] = 0x00;                     // nop
    VirtualProtect(site, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 8);
    Log("sound freeze: installed (a death's sound freeze left on by a load during it is put off at the next map's start)");
}

}  // namespace SoundFreeze
