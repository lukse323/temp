// ---------------- Havok physics on one thread (havokst.on) ----------------
// The physics world is created at every map load (exe+0x161be0, its hknpWorldCinfo at [rbp-0x70]) with simulationType 1
// (exe+0x161ccc: mov byte [rbp-0x20], 1) = the multithreaded simulation: a 16-cell dynamic space splitter and the cells'
// jobs on Havok's worker threads. Their completion order varies per launch, and with it the order of floating-point sums
// at contacts, so identical inputs could give two outcomes (e.g. a jump take-off in Dino Might). The cell counts at a
// level's first gameplay frame are the same in every launch; the divergence comes from the thread order during play.
// simulationType 0 = the single-threaded simulation with one cell, one fixed order: identical outcomes every launch, one of
// the outcomes the multithreaded simulation also produces, and a cheaper physics step (the worlds are small, so the
// thread handover cost more than the work). Patched once, before the first map load (MemoryConfiguration.igz is read
// first; LateInstall() is a fallback).
namespace HavokThreads {

static volatile LONG done = 0;
// A logging wrapper for the Havok thread pool's setup (exe+0x1619d0, hkCpuThreadPoolCinfo with m_numThreads 3).
// This build never installs it: the pool keeps the game's own worker count.
typedef void(__fastcall* InitFn)(BYTE*);
static InitFn realInit = nullptr;
static int want = -1;

static void __fastcall Init(BYTE* self) {
    Log("havok threads: the physics setup runs now (the pool gets %d worker thread(s))", want);
    realInit(self);
    Log("havok threads: the physics setup returned");
}

static void PatchSingleThreaded(BYTE* base, const char* from) {
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "havokst.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) return;
    // Steam (0x161ccc): mov byte [rbp-0x20], 1; Xbox (0x153cfa): mov byte [rbp], 1 (both = hknpWorldCinfo+0x50).
    BYTE* p = Exe::At(base, 0x161ccc);
    static const BYTE code[] = { 0xc6, 0x45, 0xe0, 0x01 };
    static const BYTE xCode[] = { 0xc6, 0x45, 0x00, 0x01 };
    if (!p || memcmp(p, Exe::xbox ? xCode : code, 4) != 0) { Log("havok st: the world setup's code differs: off"); return; }
    DWORD old = 0;
    if (VirtualProtect(p + 3, 1, PAGE_EXECUTE_READWRITE, &old)) {
        p[3] = 0x00;
        VirtualProtect(p + 3, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 4);
        Log("havok st: the physics world single-threaded, one cell (simulationType 1 -> 0, %s)", from);
    }
}

static void Patch(const char* from) {
    if (!(Exe::steam || Exe::xbox) || done) return;
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || !Exe::CodeInPlace(base)) return;
    if (InterlockedCompareExchange(&done, 1, 0) != 0) return;
    PatchSingleThreaded(base, from);
}

}  // namespace HavokThreads
