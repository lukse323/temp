// Keeps Crash's round drop shadow after a time-trial restart (a bug of the unmodified game).
// The round shadow is a VFX decal (vfx/Characters/Playable/Crash/Crash_DropShadow_Decal.igz) spawned and destroyed by the
// VSC script Scripts.Graph.Crash_DropShadow, which keeps the spawned effect in its field Vfx_Spawned_Effect_id_xsvsdxb0.
// Its respawn path (Test_Object_id_i180x1sx) spawns a new decal only when that field is null. Its destroy paths call
// CVfxNodes::destroyEffect_VSC (exe+0xfb0b0) with killImmediate unset (null accessor = false), which only flags the effect
// for a soft end ([effect + 0x54] |= 0x80 at exe+0xaa2291; killImmediate = 1 sets 0x100 at exe+0xaa2278) and leaves the
// field holding the effect until the VFX manager reaps it. The decal's particle (_infiniteInstanceLifeSpan, instance life
// span 0 .. 1 s) can outlive the soft end by up to a second. A normal death destroys the shadow early in the death
// animation (DeathMaster), long before the respawn; a time-trial restart destroys it at onCheckpointLoadStarted and
// respawns it at onCheckpointFadeInStarted shortly after. When the old particle is still alive at that point, the field is
// non-null, no new decal is spawned, and the old one disappears moments later: no shadow for the rest of the attempt.
// Fix: for Crash_DropShadow only, destroyEffect_VSC ends the effect immediately (killImmediate = 1) and clears the field
// through the same setter the spawn node uses (exe+0xcb8330, called by spawnEffect1_VSC at exe+0x10ec6d, flag 1). Visual
// only: no gameplay state or random draw is touched. On a normal death the shadow now disappears at once.
// The hook mirrors destroyEffect_VSC (exe+0xfb0b0..0xfb12a): read the field (exe+0xca0930, accessor 0 of the node's
// accessor list at +0x10), take a reference for the copy (exe+0xdf0e00), destroy through the copy (exe+0x74b060), release
// the read's reference (exe+0xdf0e10).
namespace DropShadowFix {

typedef void(__fastcall* DestroyVscFn)(BYTE* ctx, BYTE* node, void* unused);
typedef void(__fastcall* ReadObjAccFn)(BYTE* ctx, BYTE* accessor, void** outObj);
typedef void(__fastcall* WriteObjAccFn)(BYTE* ctx, BYTE* accessor, void* val, int flag);
typedef void(__fastcall* DestroyEffectFn)(void** effectPtr, BYTE killImmediate);
typedef void(__fastcall* RefFn)(void* obj);

static BYTE* base = nullptr;
static DestroyVscFn origDestroyVsc = nullptr;
// (the game's functions the hook calls, resolved for the running build at install: the Xbox build has the same ones)
static BYTE *fnRead = nullptr, *fnAddRef = nullptr, *fnDestroy = nullptr, *fnWrite = nullptr, *fnRelease = nullptr;
static volatile LONG fixedCount = 0;

// The class name of the calling script: [ctx] = the graph instance; its meta object via the first virtual function
// (two getter shapes: mov rax,[rip+x]; ret / mov rax,[rcx+x]; ret), the name at meta + 0x10.
static const char* GraphName(BYTE* ctx) {
    if (!ctx) return nullptr;
    BYTE* obj = *(BYTE**)ctx;
    if (!obj) return nullptr;
    BYTE* getter = **(BYTE***)obj;
    BYTE* meta = nullptr;
    if (getter[0] == 0x48 && getter[1] == 0x8B && getter[2] == 0x05 && getter[7] == 0xC3)
        meta = *(BYTE**)(getter + 7 + *(INT32*)(getter + 3));
    else if (getter[0] == 0x48 && getter[1] == 0x8B && getter[2] == 0x41 && getter[4] == 0xC3)
        meta = *(BYTE**)(obj + getter[3]);
    return meta ? *(const char**)(meta + 0x10) : nullptr;
}

static void __fastcall HookDestroyEffectVsc(BYTE* ctx, BYTE* node, void* unused) {
    bool isDropShadow = false;
    const char* cls = nullptr;
    __try {
        cls = GraphName(ctx);
        isDropShadow = cls && strcmp(cls, "Scripts.Graph.Crash_DropShadow") == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        isDropShadow = false;
        cls = nullptr;
    }
    if (!isDropShadow) {
        origDestroyVsc(ctx, node, unused);
        return;
    }
    __try {
        BYTE** accessors = *(BYTE***)(node + 0x10);
        BYTE* handleAcc = accessors ? accessors[0] : nullptr;
        void* effect = nullptr;
        ((ReadObjAccFn)fnRead)(ctx, handleAcc, &effect);
        void* effectCopy = effect;
        ((RefFn)fnAddRef)(effectCopy);
        ((DestroyEffectFn)fnDestroy)(&effectCopy, 1);   // killImmediate 1 ([effect + 0x54] |= 0x100)
        if (handleAcc)
            ((WriteObjAccFn)fnWrite)(ctx, handleAcc, nullptr, 1);
        ((RefFn)fnRelease)(effect);
        LONG n = InterlockedIncrement(&fixedCount);
        if (n <= 5) Log("drop shadow fix: Crash's round shadow ended at once and its handle cleared (%ld)", (long)n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("drop shadow fix: exception, the game's own remove used");
        origDestroyVsc(ctx, node, unused);
    }
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || origDestroyVsc) return;
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "dropshadow.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) return;
    // exe+0xfb0b0: mov [rsp+8],rbx | push rdi | sub rsp,0x20 | mov rdi,rcx (13 bytes, replayed by the trampoline; the
    // guard checks the function's addresses on the running build, these 13 bytes and its three known calls)
    static const BYTE expect[13] = { 0x48,0x89,0x5c,0x24,0x08, 0x57, 0x48,0x83,0xec,0x20, 0x48,0x8b,0xf9 };
    BYTE* site = Exe::At(base, 0xfb0b0);
    fnRead = Exe::At(base, 0xca0930); fnAddRef = Exe::At(base, 0xdf0e00); fnDestroy = Exe::At(base, 0x74b060);
    fnWrite = Exe::At(base, 0xcb8330); fnRelease = Exe::At(base, 0xdf0e10);
    BYTE* resume = Exe::At(base, 0xfb0bd);
    if (!site || !resume || !fnRead || !fnAddRef || !fnDestroy || !fnWrite || !fnRelease || resume != site + 13 ||
        memcmp(site, expect, sizeof(expect)) != 0 ||
        !Exe::Calls(base, 0xfb0df, 0xca0930) || !Exe::Calls(base, 0xfb111, 0x74b060) ||
        !Exe::Calls(base, 0x10ec6d, 0xcb8330)) {
        Log("drop shadow fix: guard failed, nothing changed");
        return;
    }
    BYTE* stub = (BYTE*)VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!stub) { Log("drop shadow fix: VirtualAlloc failed, nothing changed"); return; }
    BYTE* p = stub;                                   // the original's first 13 bytes + mov rax, resume (exe+0xfb0bd) | jmp rax
    memcpy(p, expect, sizeof(expect)); p += sizeof(expect);
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)resume; p += 8;
    *p++ = 0xFF; *p++ = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), stub, 32);
    DWORD old = 0, disc = 0;
    if (!VirtualProtect(site, 13, PAGE_EXECUTE_READWRITE, &old)) {
        Log("drop shadow fix: VirtualProtect failed, nothing changed");
        return;
    }
    origDestroyVsc = (DestroyVscFn)stub;
    site[0] = 0x48; site[1] = 0xB8; *(UINT64*)(site + 2) = (UINT64)&HookDestroyEffectVsc;   // mov rax, hook | jmp rax | nop
    site[10] = 0xFF; site[11] = 0xE0; site[12] = 0x90;
    VirtualProtect(site, 13, old, &disc);
    FlushInstructionCache(GetCurrentProcess(), site, 13);
    Log("drop shadow fix: installed at exe+%x (Crash_DropShadow's removes end the decal at once and clear its handle)",
        (unsigned)(site - base));
}

}  // namespace DropShadowFix
