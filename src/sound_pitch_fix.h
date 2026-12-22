// ---------------- a sound that comes back into earshot keeps its pitch ----------------
// Bug of the unmodified game: walk away from a looping sound and come back, and it plays higher each time (or lower,
// by the sound's own pitch setting) until FMOD's limit. Un-Bearable's electric fences: 1.78, 2.38, 3.18, 4.24, 5.66 ...
// A looping sound out of earshot loses its channel and its instance waits in a list ([system+0x100]); within earshot
// again it gets a new channel from the same start function as a new sound (exe+0xa1fc20). That function works the
// sound's own pitch out (exe+0xa20004: 2^(((_pitch - 127) * 10 + random) / 1200), clamped to 0.25 .. 4) and MULTIPLIES
// the instance's pitch [inst+0x98] by it. A new instance has 1.0 there; one that comes back has its pitch already in it,
// so every return multiplied it once more. (The volume beside it, [inst+0x94], is set, not multiplied.)
// Fix: a return keeps the pitch the instance had. Two calls are redirected:
//   a23a64 (the return: call a1fc20, rcx = the instance): the pitch is noted, if the instance has played before
//   ([inst+0x38], the channel's own frequency, is 0 until its first start: a sound first asked for out of earshot
//   starts here for the first time and is left to the game).
//   a20076 (in the start function, right after the multiply: call a23c20, which gives the pitch to FMOD, rcx = the
//   instance): for the instance noted, the pitch is put back before FMOD hears of it.
// Both run under the sound system's lock; the thread is checked all the same. Xbox build: a23960 is part of the update
// there, the return's call at a03889, the start function a00c40, its pitch call at a01406 to a057d0.
namespace SoundPitchFix {

typedef void(__fastcall* InstanceFn)(BYTE* inst);
static InstanceFn realStart = nullptr, realPitch = nullptr;
static BYTE* volatile backInst = nullptr;       // the instance coming back, during its start
static float backPitch = 1.0f;
static DWORD backThread = 0;
static volatile LONG kept = 0;

static void __fastcall StartAgain(BYTE* inst) {
    if (*(float*)(inst + 0x38) == 0.0f) { realStart(inst); return; }     // (never played: its first start)
    backPitch = *(float*)(inst + 0x98);
    backThread = GetCurrentThreadId();
    backInst = inst;
    realStart(inst);
    backInst = nullptr;
}

static void __fastcall PitchAtStart(BYTE* inst) {
    if (inst == backInst && GetCurrentThreadId() == backThread) {
        const float games = *(float*)(inst + 0x98);
        *(float*)(inst + 0x98) = backPitch;
        const LONG n = InterlockedIncrement(&kept);
        if (n <= 5 || (n <= 1000 && n % 100 == 0))
            Log("sound pitch: a sound back in earshot keeps its pitch %.3f (the game: %.3f) (%ld)", backPitch, games, n);
    }
    realPitch(inst);
}

static bool Redirect(BYTE* site, BYTE* to) {
    const INT64 dist = to - (site + 5);
    DWORD old = 0, discarded = 0;
    if (dist != (INT32)dist || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *(INT32*)(site + 1) = (INT32)dist;
    VirtualProtect(site, 5, old, &discarded);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || (!Exe::steam && !Exe::xbox)) return;
    const UINT32 backRva = Exe::steam ? 0xa23a64 : 0xa03889, startRva = Exe::steam ? 0xa1fc20 : 0xa00c40;
    const UINT32 callRva = Exe::steam ? 0xa20076 : 0xa01406, pitchRva = Exe::steam ? 0xa23c20 : 0xa057d0;
    // the return:   jbe +n | mov rcx,rbx | call (the start) | mov rcx,[system+0xe8] (rsi, Xbox r14)
    // the multiply: mulss xmm,[inst+0x98] | mov rcx,inst | movss [inst+0x98],xmm | call (the pitch to FMOD)
    // the base:     movss [inst+0x38],xmm0 (the channel's own frequency, after the getter)
    static const BYTE back[] = { 0x48,0x8b,0xcb, 0xe8 }, xBack[] = { 0x48,0x8b,0xcb, 0xe8 };
    static const BYTE after[] = { 0x48,0x8b,0x8e,0xe8,0x00,0x00,0x00 }, xAfter[] = { 0x49,0x8b,0x8e,0xe8,0x00,0x00,0x00 };
    static const BYTE mul[] = { 0xf3,0x0f,0x59,0x8f,0x98,0x00,0x00,0x00, 0x48,0x8b,0xcf,
                                0xf3,0x0f,0x11,0x8f,0x98,0x00,0x00,0x00, 0xe8 };
    static const BYTE xMul[] = { 0xf3,0x0f,0x59,0x86,0x98,0x00,0x00,0x00, 0x48,0x8b,0xce,
                                 0xf3,0x0f,0x11,0x86,0x98,0x00,0x00,0x00, 0xe8 };
    static const BYTE own[] = { 0xf3,0x0f,0x11,0x47,0x38 }, xOwn[] = { 0xf3,0x0f,0x11,0x46,0x38 };
    BYTE* backSite = base + backRva;
    BYTE* callSite = base + callRva;
    BYTE* ownSite = base + (Exe::steam ? 0xa1ffff : 0xa01389);
    const bool same =
        memcmp(backSite - 3, Exe::steam ? back : xBack, 4) == 0 && memcmp(backSite + 5, Exe::steam ? after : xAfter, 7) == 0 &&
        memcmp(callSite - 19, Exe::steam ? mul : xMul, sizeof(mul)) == 0 &&
        memcmp(ownSite, Exe::steam ? own : xOwn, sizeof(own)) == 0 &&
        backSite + 5 + *(const INT32*)(backSite + 1) == base + startRva &&
        callSite + 5 + *(const INT32*)(callSite + 1) == base + pitchRva;
    if (!same) { Log("sound pitch: guard failed, nothing installed"); return; }
    BYTE* stub = nullptr;
    for (INT64 d = 0x1000000; d < 0x70000000 && !stub; d += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("sound pitch: no room for its stub near the game, nothing installed"); return; }
    realStart = (InstanceFn)(base + startRva);
    realPitch = (InstanceFn)(base + pitchRva);
    void* const to[2] = { (void*)&StartAgain, (void*)&PitchAtStart };
    for (int i = 0; i < 2; i++) {                       // mov rax, function | jmp rax
        BYTE* p = stub + 0x20 * i;
        *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)to[i]; p += 8;
        *p++ = 0xFF; *p++ = 0xE0;
    }
    FlushInstructionCache(GetCurrentProcess(), stub, 0x40);
    // (the pitch call first: alone it changes nothing)
    if (!Redirect(callSite, stub + 0x20) || !Redirect(backSite, stub)) {
        Redirect(callSite, base + pitchRva);
        Log("sound pitch: VirtualProtect failed, nothing installed");
        return;
    }
    Log("sound pitch: installed (a looping sound back in earshot keeps its pitch; the game multiplied it again)");
}

}  // namespace SoundPitchFix
