// Ends a looping sound that is played again at its own stop event with that stop (the stuck falling wind).
// A bug of the unmodified game: in Crash 1 the falling wind can keep playing until the next level.
// Crash's falling wind (FX_CB_Fall_WindLoop, very quiet) is an entity loop sound: its start event calls
// CGameSound::updateEntityLoopSound (exe+0x2f8270) with duration -1 = "never ends", its stop event with +0.1 s. The entry
// (CGameSound+0x48, key = entity + sound; value +8 the instance, +0x18 the tick it ends at, -1 = never) is ended by
// updateLoopSounds (exe+0x32c950) once that tick passes. When many sounds play at once (e.g. a spin that hits a row of
// bats while Crash drops into a hole in Lost City), the sound system takes the quiet wind's voice mid-fall (exe+0xa220a2:
// no longer playing -> stopped) and the entry keeps the dead instance. At the stop event the function finds the entry,
// copies its value (exe+0x2f838e, including the end tick -1), sees the instance is gone (exe+0x2f83a7) and plays the
// sound again (exe+0x2f83d5..0x2f84b8) to resume it, storing the COPIED end tick: -1. Only the path where the instance
// still plays writes the call's own end tick (exe+0x2f83a9: mov [rbp-8],ebx). So the stop starts a new wind that never
// ends, until the next level unloads every sound.
// Fix: the dead-instance path gets the same store as the live one, so the sound played again carries the end tick this
// call asked for (a stop: 0.1 s, a short blip under its 1.1 s fade-in; a start: -1 as before). ebx still holds that tick
// there (set at exe+0x2f830a, kept across the calls since rbx is callee-saved). This applies to every entity loop sound;
// nothing else changes: the game's own replay of the sound, its timing and every other path stay as they are.
namespace FallSoundFix {

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    char flagPath[MAX_PATH];
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "fallsoundfix.on");
    if (GetFileAttributesA(flagPath) == INVALID_FILE_ATTRIBUTES) {
        Log("fall sound fix: fallsoundfix.on not present at start, nothing installed");
        return;
    }
    // Steam: 2f83a4 test rax,rax | je 2f83d5 | mov [rbp-8],ebx; 2f83d5 mov rbx,[r13+0x48] | lea rcx,[rbp-0x30] | call
    static const BYTE liveCode[8] = { 0x48,0x85,0xC0, 0x74,0x2C, 0x89,0x5D,0xF8 };
    static const BYTE siteCode[9] = { 0x49,0x8B,0x5D,0x48, 0x48,0x8D,0x4D,0xD0, 0xE8 };
    // Xbox (function at 0x21b6d0, the same bug): 21b8a8 copies the old end tick -1 to [rbp-1]; 21b8f2 test rax,rax |
    // je 21b955 | mov rsi,[rbp-0x11] | mov [rbp-1],ebx; dead path 21b955 mov r13,[rbp+0x4f] | lea rcx,[rbp-0x29] |
    // mov rbx,[r13+0x48] | call.
    static const BYTE xLiveCode[12] = { 0x48,0x85,0xC0, 0x74,0x5E, 0x48,0x8B,0x75,0xEF, 0x89,0x5D,0xFF };
    static const BYTE xSiteCode[13] = { 0x4C,0x8B,0x6D,0x4F, 0x48,0x8D,0x4D,0xD7, 0x49,0x8B,0x5D,0x48, 0xE8 };
    BYTE* live = Exe::At(base, 0x2f83a4);
    BYTE* site = Exe::steam ? (base + 0x2f83d5) : (live ? live + 0x63 : nullptr);
    bool ok = live && site && (Exe::steam
        ? (memcmp(live, liveCode, sizeof(liveCode)) == 0 && memcmp(site, siteCode, sizeof(siteCode)) == 0)
        : (memcmp(live, xLiveCode, sizeof(xLiveCode)) == 0 && memcmp(site, xSiteCode, sizeof(xSiteCode)) == 0));
    if (!ok) {
        Log("fall sound fix: guard failed, nothing installed");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 delta = 0x1000000; delta < 0x70000000 && !stub; delta += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("fall sound fix: no stub allocation, nothing installed"); return; }
    // Called from the site: rbp is still the game's frame; nothing is touched but what the two moved instructions write.
    BYTE* p = stub;
    if (Exe::steam) {
        *p++ = 0x89; *p++ = 0x5D; *p++ = 0xF8;                      // mov [rbp-8], ebx   (the fix: this call's end tick)
        *p++ = 0x49; *p++ = 0x8B; *p++ = 0x5D; *p++ = 0x48;         // mov rbx, [r13+0x48] (the game's, moved)
        *p++ = 0x48; *p++ = 0x8D; *p++ = 0x4D; *p++ = 0xD0;         // lea rcx, [rbp-0x30] (the game's, moved)
    } else {
        *p++ = 0x89; *p++ = 0x5D; *p++ = 0xFF;                      // mov [rbp-1], ebx    (the fix: this call's end tick)
        *p++ = 0x4C; *p++ = 0x8B; *p++ = 0x6D; *p++ = 0x4F;         // mov r13, [rbp+0x4f] (the game's, moved)
        *p++ = 0x48; *p++ = 0x8D; *p++ = 0x4D; *p++ = 0xD7;         // lea rcx, [rbp-0x29] (the game's, moved)
    }
    *p++ = 0xC3;                                                    // ret
    FlushInstructionCache(GetCurrentProcess(), stub, p - stub);
    INT64 distance = stub - (site + 5);
    DWORD old = 0;
    if (distance != (INT32)distance || !VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &old)) {
        Log("fall sound fix: the site could not be written, nothing installed");
        return;
    }
    site[0] = 0xE8; *(INT32*)(site + 1) = (INT32)distance;      // call stub
    site[5] = 0x0F; site[6] = 0x1F; site[7] = 0x00;             // nop
    VirtualProtect(site, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 8);
    Log("fall sound fix: installed (a looping sound played again at its stop ends with the stop)");
}

}  // namespace FallSoundFix
