// Fixes a memory leak in the time-trial leaderboard entry builder.
// When online on the "Enter your initials" screen after a new best time, the game periodically rebuilds the
// leaderboard entry list in 0x1b27f0, allocating 0xa8-byte entries and an array in the MP_NETWORK pool and
// handing them to a new list object. At 0x1b2b6b (`mov byte ptr [rax+0xac], 0`), it clears the list's ownership
// flag; the list destructor (0xc3ec50, vtable slot 7) only frees the entries and array when [this+0xac] is non-zero,
// leaking 2 allocations per rebuild (the other list builder at 0x176be0 -> 0xc54e10 sets this flag to 1).
// Patching the immediate byte at 0x1b2b6b+6 (the final byte of the 21-byte guarded sequence) from 0 to 1 gives
// the list ownership so its destructor frees the entries.
namespace LeaderboardEntries {

static bool done = false;

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || done) return;
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "leaderentries.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) return;
    done = true;
    // mov [rax+0xa0], r12 | mov [rax+0xa8], r13d | mov byte ptr [rax+0xac], 0   (the last byte is the flag)
    static const BYTE kSite[21] = { 0x4c,0x89,0xa0,0xa0,0x00,0x00,0x00, 0x44,0x89,0xa8,0xa8,0x00,0x00,0x00,
                                    0xc6,0x80,0xac,0x00,0x00,0x00,0x00 };
    BYTE* p = Exe::At(base, 0x1b2b5d);                  // (Xbox build: exe+0x1a5bcb, the same 21 bytes)
    UINT32 at = p ? (UINT32)(p - base) + 14 : 0;
    if (!p || memcmp(p, kSite, sizeof(kSite)) != 0) {
        Log("leaderboard entries: guard failed at exe+%x, nothing changed", at);
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(p + 20, 1, PAGE_EXECUTE_READWRITE, &old)) {
        Log("leaderboard entries: VirtualProtect failed (%lu), nothing changed", GetLastError());
        return;
    }
    p[20] = 1;
    VirtualProtect(p + 20, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p + 20, 1);
    Log("leaderboard entries: installed at exe+%x (a rebuilt entry list owns its entries: the game's cleanup frees them)",
        at);
}

}  // namespace LeaderboardEntries
