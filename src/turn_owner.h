// ---------------- deterministic turning ownership and deferred turning updates ----------------
// Fixes launch-dependent steering/turn-rate differences caused by the hash-ordered behavior state walk (0x33e200):
// 1. Same-update ownership tie-breaker (0x33e7d0):
//    Entering a slide late from a spin activates both the run turning handler (turn speed +0x60 = 10800) and the
//    slide turning handler (+0x60 = 0) in the same update, both at priority +0x68 = 0. 0x33e7d0 assigns ownership
//    (comp+0xa0) whenever priority >= current owner's priority, so whichever handler walks last wins. When the run
//    handler owns, it writes turn rate (comp+0x50, CTurningBehaviorData::_turnRate), bound by 0x388fe0 to behavior
//    variable 2 so the slide steers; when the 0-speed slide handler wins, turn rate stays 0 and heading locks.
//    Fix: prevent a 0-speed handler from displacing an equal-priority positive-speed handler that claimed the same
//    turning component earlier in the same update (leaving later-update claims, unequal priorities, and releases
//    at 0x369db0 untouched).
// 2. Deferred turning updates (0x33e200 / 0x37d350 / 0x34a350):
//    A leaving turning handler's exit (0x34a350) zeroes comp+0x50 (turn rate) and comp+0x68 (lean) before releasing
//    ownership (0x369db0) even when it is not the owner; similarly, state transitions can queue graph events before
//    or after the owner's turning update (0x37d350, called via vtable +0xb8 from 0x383f30). Deferring all turning
//    handler updates until the end of the enclosing state walk (and skipping any handler whose state exited later
//    in that walk) ensures exits and state transitions always precede turning updates consistently across launches.
namespace TurnOwner {

static bool on = false, onTie = false, onRate = false;
static BYTE* base = nullptr;
typedef void(__fastcall* ClaimFn)(BYTE*, BYTE*);
static ClaimFn realClaim = nullptr;
typedef UINT64(__fastcall* TurnFn)(BYTE*, BYTE*, BYTE*, void*);
static TurnFn realTurn = nullptr;
typedef void(__fastcall* ExitFn)(BYTE*, BYTE*);
static ExitFn realExit = nullptr;
struct Last { BYTE* comp; UINT32 frame; BYTE* owner; };
static Last last[32];
static volatile LONG kept = 0, told = 0;

static UINT32 Frame() {
    BYTE* clock = *(BYTE**)Exe::AtZ(base, 0x1a61888);
    return clock ? *(UINT32*)(clock + 0x20) : 0;
}

typedef UINT64(__fastcall* WalkFn)(BYTE*, void*, void*, void*);
static WalkFn realWalk = nullptr;
static UINT32 walkCounter = 0, curWalk = 0;             // (the walk being run; 0 = none; main thread only)

// Defer turning handler updates (0x37d350, return value ignored by 0x383f30) to the end of the enclosing
// behavior state walk (0x33e200), skipping any handler that exited (0x34a350) later during the same walk.
static bool onLast = false;
struct Deferred { BYTE* h; BYTE* ent; BYTE* holder; void* d; UINT32 walk; };
static Deferred deferred[64];
static int nDeferred = 0;
static bool flushing = false;
struct Exited { BYTE* h; UINT32 walk; };
static Exited exited[32];
static int exitedNext = 0;
static volatile LONG heldRun = 0, heldSkipped = 0, heldOverflow = 0, toldSkip = 0;

static bool DeferTurn(BYTE* h, BYTE* ent, BYTE* holder, void* d) {   // true = held (the caller returns 0)
    if (!onLast || flushing || !curWalk) return false;
    if (nDeferred >= 64) { InterlockedIncrement(&heldOverflow); return false; }   // (never seen: run in place)
    deferred[nDeferred++] = { h, ent, holder, d, curWalk };
    return true;
}

static void NoteExit(BYTE* h) {
    if (!onLast || !curWalk) return;
    exited[exitedNext] = { h, curWalk };
    exitedNext = (exitedNext + 1) % 32;
}

static void FlushWalk(UINT32 walk) {
    if (!nDeferred) return;
    flushing = true;
    int keep = 0;
    for (int i = 0; i < nDeferred; i++) {
        Deferred x = deferred[i];
        if (x.walk != walk) { deferred[keep++] = x; continue; }   // (an outer walk's: flushed at its own end)
        bool gone = false;
        for (int k = 0; k < 32; k++) if (exited[k].walk == walk && exited[k].h == x.h) gone = true;
        if (gone) {
            InterlockedIncrement(&heldSkipped);
            if (InterlockedIncrement(&toldSkip) <= 10)
                Log("turn last: update %u: the turning handler %p exited later in the walk: its held update not run", Frame(), x.h);
            continue;
        }
        ((TurnFn)Exe::At(base, 0x37d350))(x.h, x.ent, x.holder, x.d);   // (through whatever hook is on)
        InterlockedIncrement(&heldRun);
    }
    nDeferred = keep;
    flushing = false;
}

static UINT64 __fastcall Walk(BYTE* sc, void* b, void* c, void* d) {
    UINT32 prev = curWalk;
    UINT32 mine = ++walkCounter;
    if (!mine) mine = ++walkCounter;
    curWalk = mine;
    UINT64 r = realWalk(sc, b, c, d);
    FlushWalk(mine);                                    // run deferred turning updates at the end of the walk
    curWalk = prev;
    return r;
}


static UINT64 __fastcall Turn(BYTE* h, BYTE* ent, BYTE* holder, void* d) {
    if (DeferTurn(h, ent, holder, d)) return 0;         // defer until the enclosing state walk finishes
    UINT64 r = realTurn(h, ent, holder, d);
    return r;
}

// A handler's exit (34a350: rcx the handler, rdx the entity).
static void __fastcall Exit(BYTE* h, BYTE* ent) {
    realExit(h, ent);
    NoteExit(h);                                        // mark h exited so any deferred update in this walk is skipped
}

// After the game's claim of handler h on component comp; `before` = the owner before it.
static void After(BYTE* comp, BYTE* h, BYTE* before) {
    if (!on || !comp || !h) return;
    if (!onTie) return;
    UINT32 fr = Frame();
    Last* L = nullptr;
    for (int i = 0; i < 32 && !L; i++)
        if (last[i].comp == comp || !last[i].comp) L = &last[i];
    if (!L) {                                           // (full: the slot of the oldest update)
        L = &last[0];
        for (int i = 1; i < 32; i++) if (last[i].frame < L->frame) L = &last[i];
        L->comp = nullptr;
    }
    BYTE* now = *(BYTE**)(comp + 0xa0);
    if (before && before != h && now == h && L->comp == comp && L->frame == fr && L->owner == before &&
        *(float*)(h + 0x68) == *(float*)(before + 0x68) && *(float*)(h + 0x60) == 0.0f && *(float*)(before + 0x60) > 0.0f) {
        *(BYTE**)(comp + 0xa0) = before;
        now = before;
        InterlockedIncrement(&kept);
        if (InterlockedIncrement(&told) <= 20)
            Log("turn owner: update %u: a 0-speed claim (%p) left the component %p with the turning handler %p (speed %.0f) "
                "claimed earlier in the same update", fr, h, comp, before, *(float*)(before + 0x60));
    }
    L->comp = comp;
    L->frame = fr;
    L->owner = now;
}

static void __fastcall Claim(BYTE* comp, BYTE* h) {
    BYTE* before = *(BYTE**)(comp + 0xa0);
    realClaim(comp, h);
    After(comp, h, before);
}

// Xbox build: the turning claim 0x33e7d0 is inlined into the turning handler's enter 0x327580; this is called from
// 0x327688 after h is added to comp+0x88's list. It runs the same owner priority update as 0x327688..0x3276a5, then After().
static void __fastcall XboxClaimFinish(BYTE* comp, BYTE* h) {
    BYTE* before = *(BYTE**)(comp + 0xa0);
    if (!before || *(float*)(h + 0x68) >= *(float*)(before + 0x68))
        *(BYTE**)(comp + 0xa0) = h;
    After(comp, h, before);
}

static void InstallWalk() {                             // hook state walk 0x33e200 to flush deferred turning updates
    if (!onLast) return;
    if (!DetourOn(Exe::At(base, 0x33e200), (void*)Walk, (void**)&realWalk, "turn rate: state walk 33e200")) {
        if (onLast) { onLast = false; onRate = false; Log("turn last: the walk not hooked: off (parts off too)"); }
    } else if (onLast) Log("turn last: on (the turning updates last in every walk; parts 1..3 off)");
}

static void Install() {
    if (on) return;
    base = (BYTE*)GetModuleHandleW(nullptr);
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    char lastFlag[MAX_PATH];
    strcpy_s(lastFlag, flag);
    strcat_s(flag, "turnowner.on");
    strcat_s(lastFlag, "turnlast.on");
    onTie = GetFileAttributesA(flag) != INVALID_FILE_ATTRIBUTES;
    onRate = false;
    onLast = GetFileAttributesA(lastFlag) != INVALID_FILE_ATTRIBUTES;
    if (onLast) { onRate = true; }                      // deferred turning updates require the update and exit hooks
    if (!onTie) Log("turn owner: turnowner.on not present, the tie rule off");
    if (!onTie && !onRate) return;
    BYTE* ex = Exe::At(base, 0x34a350);
    BYTE* tu = Exe::At(base, 0x37d350);
    BYTE* xClaimSite = nullptr;
    if (Exe::steam) {
        // the claim's own code (33e7d0): mov [rsp+0x10],rdx | push rbx | sub rsp,0x20 | mov rbx,rcx | add rcx,0x88
        static const BYTE code[] = { 0x48,0x89,0x54,0x24,0x10, 0x53, 0x48,0x83,0xec,0x20, 0x48,0x8b,0xd9, 0x48,0x81,0xc1,0x88,0x00,0x00,0x00 };
        if (memcmp(base + 0x33e7d0, code, sizeof(code)) != 0) { Log("turn owner: the claim's code differs: off"); onTie = onRate = false; return; }
    } else if (Exe::xbox) {
        // Xbox build: the turning claim 0x33e7d0 is inlined in the handler's enter 0x327580 (Steam 0x33df20); its owner
        // check and store at +0x108 (0x327688).
        BYTE* enter = Exe::At(base, 0x33df20);
        static const BYTE xClaim[] = { 0x48,0x8b,0x86,0xa0,0x00,0x00,0x00, 0x48,0x85,0xc0, 0x74,0x0b,
                                       0xf3,0x0f,0x10,0x47,0x68, 0x0f,0x2f,0x40,0x68, 0x72,0x07,
                                       0x48,0x89,0xbe,0xa0,0x00,0x00,0x00 };
        xClaimSite = enter ? enter + 0x108 : nullptr;
        if (!xClaimSite || memcmp(xClaimSite, xClaim, sizeof(xClaim)) != 0) { Log("turn owner: the Xbox claim's code differs: off"); onTie = onRate = false; return; }
    }
    if (onRate) {
        if (Exe::steam) {
            // the exit (34a350): its prologue, and at +0x43 xor eax,eax | mov [rsi+0x68],eax | mov [rsi+0x50],eax
            // (the zeroing before the release); the update (37d350): at +0x47 cmp [rax+0xa0],rbx (the owner check)
            // and the one turn-rate write movss [rsi+0x50],xmm6 within it.
            static const BYTE exitHead[] = { 0x48,0x89,0x5c,0x24,0x08, 0x48,0x89,0x6c,0x24,0x10, 0x48,0x89,0x74,0x24,0x18, 0x57, 0x48,0x83,0xec,0x40 };
            static const BYTE exitZero[] = { 0x33,0xc0, 0x89,0x46,0x68, 0x89,0x46,0x50 };
            static const BYTE turnOwner[] = { 0x48,0x39,0x98,0xa0,0x00,0x00,0x00 };
            static const BYTE turnWrite[] = { 0xf3,0x0f,0x11,0x76,0x50 };
            int writes = 0;
            for (int i = 0; i < 0x500; i++) if (memcmp(tu + i, turnWrite, sizeof(turnWrite)) == 0) writes++;
            if (memcmp(ex, exitHead, sizeof(exitHead)) != 0 || memcmp(ex + 0x43, exitZero, sizeof(exitZero)) != 0 ||
                memcmp(tu + 0x47, turnOwner, sizeof(turnOwner)) != 0 || writes != 1) {
                Log("turn rate: the exit's or the update's code differs (writes seen %d): off", writes);
                onRate = false;
            }
        } else if (Exe::xbox) {
            // Xbox build: exit 0x332bf0 (sub rsp,0x30; zeroing [rax+0x68] / [rax+0x50] at +0x3d), update 0x369000 (the
            // owner check cmp [rax+0xa0],rdi at +0x44; the one movss [r14+0x50],xmm6 at +0x42f).
            static const BYTE xExitHead[] = { 0x48,0x89,0x5c,0x24,0x08, 0x48,0x89,0x6c,0x24,0x10, 0x48,0x89,0x74,0x24,0x18, 0x57, 0x48,0x83,0xec,0x30 };
            static const BYTE xExitZero[] = { 0x33,0xdb, 0x48,0x8b,0xcd, 0x48,0x8b,0xf8, 0x89,0x58,0x68, 0x89,0x58,0x50 };
            static const BYTE xTurnOwner[] = { 0x48,0x39,0xb8,0xa0,0x00,0x00,0x00 };
            static const BYTE xTurnWrite[] = { 0xf3,0x41,0x0f,0x11,0x76,0x50 };
            int writes = 0;
            if (tu) for (int i = 0; i < 0x620; i++) if (memcmp(tu + i, xTurnWrite, sizeof(xTurnWrite)) == 0) writes++;
            if (!ex || !tu || memcmp(ex, xExitHead, sizeof(xExitHead)) != 0 || memcmp(ex + 0x3d, xExitZero, sizeof(xExitZero)) != 0 ||
                memcmp(tu + 0x44, xTurnOwner, sizeof(xTurnOwner)) != 0 || writes != 1) {
                Log("turn rate: the Xbox exit's or update's code differs (writes seen %d): off", writes);
                onRate = false;
            }
        }
    }
    if (!onTie && !onRate) return;
    on = true;
    if (Exe::steam) {
        if (!DetourOn(base + 0x33e7d0, (void*)Claim, (void**)&realClaim, "turn owner: turning claim 33e7d0")) {
            on = onTie = onRate = false;
            return;
        }
    } else if (Exe::xbox) {
        BYTE* stub = nullptr;
        for (INT64 d = 0x1000000; d < 0x70000000 && !stub; d += 0x1000000) {
            stub = (BYTE*)VirtualAlloc(base + d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (!stub) stub = (BYTE*)VirtualAlloc(base - d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        }
        if (!stub) { Log("turn owner: no stub page near the exe: off"); on = onTie = onRate = false; return; }
        // sub rsp,0x28 | mov rcx,rsi | mov rdx,rdi | mov rax,XboxClaimFinish | call rax | add rsp,0x28 | ret
        BYTE* p = stub;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 0x28;
        *p++ = 0x48; *p++ = 0x89; *p++ = 0xf1;
        *p++ = 0x48; *p++ = 0x89; *p++ = 0xfa;
        *p++ = 0x48; *p++ = 0xb8; *(UINT64*)p = (UINT64)&XboxClaimFinish; p += 8;
        *p++ = 0xff; *p++ = 0xd0;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 0x28;
        *p++ = 0xc3;
        FlushInstructionCache(GetCurrentProcess(), stub, p - stub);
        INT64 dist = stub - (xClaimSite + 5);
        DWORD old = 0, disc = 0;
        if (dist != (INT32)dist || !VirtualProtect(xClaimSite, 7, PAGE_EXECUTE_READWRITE, &old)) {
            Log("turn owner: Xbox claim site could not be written: off");
            on = onTie = onRate = false;
            return;
        }
        xClaimSite[0] = 0xe8; *(INT32*)(xClaimSite + 1) = (INT32)dist;   // call stub
        xClaimSite[5] = 0xeb; xClaimSite[6] = 0x17;                      // jmp 0x3276a6 (past the inlined owner update)
        VirtualProtect(xClaimSite, 7, old, &disc);
        FlushInstructionCache(GetCurrentProcess(), xClaimSite, 7);
    }
    if (onRate && (!DetourOn(tu, (void*)Turn, (void**)&realTurn, "turn rate: turning update 37d350") ||
                   !DetourOn(ex, (void*)Exit, (void**)&realExit, "turn rate: handler exit 34a350")))
        onRate = false;
    if (onRate) InstallWalk();
    Log("turn owner: on; tie rule %s, turn rate %s (part 3 %s, turn last %s)", onTie ? "on" : "off", onRate ? "on" : "off",
        "off",
        onLast ? "on" : "off");
}

}  // namespace TurnOwner
