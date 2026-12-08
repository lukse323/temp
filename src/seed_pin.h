// ---------------- deterministic RNG state at every map start ----------------
// Resets the engine's gameplay, script, and AI Park-Miller RNGs (state *= 0x41a7; paired float in [1, 2) =
// (state & 0x7fffff) | 0x3f800000) to a fixed initial state at every map start (invoked from SoundFreeze's hook at
// exe+0x30de96, before map entities and scripts load) and detours clock/calendar-seeded script RNG sources:
//  1. Boot-seeded gameplay generators (normally seeded once in exe+0x13d180 from low 32 bits of boot QPC at
//     exe+0x1ad12a8, or 1 under "-st"): CClient ([exe+0x1a64690]) +0xa4/+0xa8, Random::_Random (exe+0x1a1a920/+924),
//     and the VSC global (exe+0x1a1a918/+91c, written by exe+0xcbc2e0) -> reset to seed 1.
//  2. Clock-seeded script generators:
//     A. igVscAccessListRandomNode (exe+0xcb6df0) lazily seeds static state (exe+0x1ac8030/+034, guard 0x1ac8038)
//        from elapsed time (exe+0x136580 at 0xcb6ed1): hooked to return 1 for that caller and reset to seed 1 per map.
//     B. igVscShuffleInt*Node's helper (exe+0xcb7730) seeds each call from (QPC - bootQPC) >> shift (exe+0xe544b0 at
//        0xcb7858, boot 0x1ad12a8, shift 0x1ad1318): hooked to return a per-map monotonic counter (1, 2, 3, ...).
//  3. AI system generators in CAISystem ([exe+0x1a9bde0]): six Park-Miller generators initialized to (1, 1.0f) once
//     at boot and not reset by CAISystem::onMapLoad (exe+0x35ee60, called at 0x30de7d, which only resets +0x38 frame
//     counters): CMassAIMovementCoordinator (+0x20 -> +0x70, ctor 0x5e081f, draw 0x51d1e2), CAIAttackCoordinator
//     (+0x30 -> +0x54, ctor 0x68d3ec, draw 0x50c2ba), and four CWorkDistributor instances (ctor 0x9b6dd, draw 0x19a160)
//     at +0x18, +0x28, [+0x38]+0x10, and [+0x20]+0x50 (each at +0x30) -> reset to (1, 1.0f) per map.
//  4. CZoneInfoNodes::getIsFeatured_VSC (exe+0x754870) seeds from calendar day (exe+0xe55aa0 -> 0xe191b0 at 0x754a90,
//     divided by 86400): hooked to return day 1 (86400 s) for that caller.
//  5. Camera shake generators: each camera system instance's Park-Miller state (+0x20 / +0x24, constructor exe+0x593d0d,
//     draw exe+0x366c40) outlives map loads and RESTARTs -> reset to (1, 1.0f) per map.
//  6. VFX context generator: every new effect instance takes its seed from the effects context ([[exe+0x1a5b010]+0x10],
//     vtable exe+0x13a6a78) +0xc4 / float +0xc8 (copied at exe+0xa2c5a5, advanced at exe+0xa2c5b0; handed to particle
//     contexts without a parent at exe+0xa84e84). It is only initialized once, so its state at a map start depends on
//     prior effects; crate debris pieces are physics bodies whose spawn orientation comes from it -> reset to (1, 1.0f)
//     per map.
// Guarded by byte/call checks on every generator's seed, constructor, draw, and onMapLoad site before hooking.
namespace SeedPin {

typedef UINT64(__fastcall* ElapsedFn)();
typedef UINT64(__fastcall* CounterFn)();
static bool on = false;
static BYTE* base = nullptr;
static volatile LONG pins = 0, shuffles = 0, listSeeds = 0;
static ElapsedFn realElapsed = nullptr;
static CounterFn realCounter = nullptr;
static UINT_PTR listRet = 0, shuffleRet = 0;
typedef UINT64(__fastcall* DayFn)(void*);
static DayFn realDay = nullptr;
static UINT_PTR dayRet = 0;
static volatile LONG dayHits = 0;

static UINT32 Put(BYTE* state, UINT32 seed) {
    UINT32 old = *(UINT32*)state;
    UINT32 s = seed * 0x41a7u;
    *(UINT32*)state = s;
    *(UINT32*)(state + 4) = (s & 0x7fffffu) | 0x3f800000u;
    return old;
}

static UINT32 PutFresh(BYTE* state) {                   // (the AI constructors' own state: 1 and the float 1.0)
    UINT32 old = *(UINT32*)state;
    *(UINT32*)state = 1;
    *(UINT32*)(state + 4) = 0x3f800000u;
    return old;
}

static UINT64 __fastcall Day(void* when) {              // (exe+e191b0: a date -> seconds; getIsFeatured_VSC's read -> day 1)
    if (on && (UINT_PTR)_ReturnAddress() == dayRet) {      // (on: every hook in place, see Install)
        if (InterlockedIncrement(&dayHits) <= 5) Log("seed pin: the featured-zone node ran: its day seed set to 1 (not the date)");
        return 86400;
    }
    return realDay(when);
}


static UINT64 __fastcall Elapsed() {                    // (exe+136580: the list-random node's one seed read -> 1)
    if (on && (UINT_PTR)_ReturnAddress() == listRet) {
        if (InterlockedIncrement(&listSeeds) <= 5) Log("seed pin: the list-random node's generator seeded with 1 (not the clock)");
        return 1;
    }
    return realElapsed();
}

static UINT64 __fastcall Counter() {                    // (exe+e544b0: QPC; the shuffle helper's read -> the map's count)
    UINT_PTR ret = (UINT_PTR)_ReturnAddress();
    if (on && ret == shuffleRet) {
        UINT64 n = (UINT64)(UINT32)InterlockedIncrement(&shuffles);
        return *(UINT64*)Exe::At(base, 0x1ad12a8) + (n << (BYTE)*(UINT64*)Exe::At(base, 0x1ad1318));
    }
    // Xbox build: igVscAccessListRandomNode (0xc8e540) inlines 0x136580 and calls QPC (0xe47440) directly at 0xc8e872;
    // return a QPC value whose (((qpc - boot) >> shift) << 13) / freq == 1.
    if (on && Exe::xbox && ret == listRet) {
        if (InterlockedIncrement(&listSeeds) <= 5) Log("seed pin: the list-random node's generator seeded with 1 (not the clock)");
        UINT64 freq = *(UINT64*)Exe::At(base, 0x1ad12d8);
        UINT64 ticks = freq >= 8192 ? ((freq + 8191) >> 13) : 1;
        return *(UINT64*)Exe::At(base, 0x1ad12a8) + (ticks << (BYTE)*(UINT64*)Exe::At(base, 0x1ad1318));
    }
    return realCounter();
}

static void AtMapStart() {
    if (!on) return;
    BYTE* client = *(BYTE**)Exe::At(base, 0x1a64690);
    UINT32 a = client ? Put(client + 0xa4, 1) : 0;
    UINT32 b = Put(Exe::At(base, 0x1a1a920), 1);
    UINT32 c = Put(Exe::At(base, 0x1a1a918), 1);
    UINT32 d = Put(Exe::At(base, 0x1ac8030), 1);        // (A: if the node never ran yet, its first run seeds 1 too)
    LONG used = InterlockedExchange(&shuffles, 0);      // (B: the count starts again)
    // the AI system's six (a part not made yet = skipped, 0 in the log)
    UINT32 ai[6] = { 0, 0, 0, 0, 0, 0 };
    int aiN = 0;
    BYTE* sys = *(BYTE**)Exe::At(base, 0x1a9bde0);
    BYTE *mass = nullptr, *atk = nullptr, *dist[4] = { nullptr, nullptr, nullptr, nullptr };
    if (sys) {
        mass = *(BYTE**)(sys + 0x20);
        atk = *(BYTE**)(sys + 0x30);
        BYTE* targets = *(BYTE**)(sys + 0x38);
        dist[0] = *(BYTE**)(sys + 0x18);                // (AI updates)
        dist[1] = *(BYTE**)(sys + 0x28);                // (aggro updates)
        dist[2] = targets ? *(BYTE**)(targets + 0x10) : nullptr;  // (the target pool)
        dist[3] = mass ? *(BYTE**)(mass + 0x50) : nullptr;        // (navigation)
        BYTE* at[6] = { mass ? mass + 0x70 : nullptr, atk ? atk + 0x54 : nullptr, dist[0] ? dist[0] + 0x30 : nullptr,
                        dist[1] ? dist[1] + 0x30 : nullptr, dist[2] ? dist[2] + 0x30 : nullptr,
                        dist[3] ? dist[3] + 0x30 : nullptr };
        for (int i = 0; i < 6; i++)
            if (at[i]) { ai[i] = PutFresh(at[i]); aiN++; }
    }
    // Camera shake generator: each camera system instance (the camera manager [exe+0x1a890e0]'s list: +0x20 -> count
    // +0x10, items +0x20) has its own Park-Miller state at +0x20 / +0x24 (constructor exe+0x593d0d: 1 and 1.0f; draw
    // exe+0x366c40). It outlives map loads and RESTARTs, so a shake before a RESTART changed the next run's shakes.
    // Only a slot that looks like this generator is reset: fresh (1 / 1.0f) or drawn (its float = the state's low 23 bits
    // under 1.0's exponent, as the draw writes it); anything else is counted and left alone.
    UINT32 cam0 = 0;
    int camN = 0, camOdd = 0;
    BYTE* cameras = *(BYTE**)Exe::At(base, 0x1a890e0);
    BYTE* camList = cameras ? *(BYTE**)(cameras + 0x20) : nullptr;
    if (camList) {
        INT32 count = *(INT32*)(camList + 0x10);
        BYTE** items = *(BYTE***)(camList + 0x20);
        if (items && count > 0 && count <= 64)
            for (INT32 i = 0; i < count; i++) {
                if (!items[i]) continue;
                UINT32 s = *(UINT32*)(items[i] + 0x20), f = *(UINT32*)(items[i] + 0x24);
                if ((s == 1 && f == 0x3f800000u) || f == ((s & 0x7fffffu) | 0x3f800000u)) {
                    UINT32 old = PutFresh(items[i] + 0x20);
                    if (!camN) cam0 = old;
                    camN++;
                } else {
                    camOdd++;
                }
            }
    }
    // VFX context generator (see 6. above): reset to (1, 1.0f) when the context exists
    UINT32 fx0 = 0;
    bool fxSet = false;
    BYTE* vfx = *(BYTE**)Exe::At(base, 0x1a5b010);
    BYTE* vc = vfx ? *(BYTE**)(vfx + 0x10) : nullptr;
    if (vc && *(BYTE**)vc == Exe::At(base, 0x13a6a78)) {
        fx0 = PutFresh(vc + 0xc4);
        fxSet = true;
    }
    LONG n = InterlockedIncrement(&pins);
    if (n <= 20)
        Log("seed pin: map start %d: the generators set to seed 1 (they were client %08x%s, Random %08x, VSC %08x, list "
            "%08x), shuffle count back to 0 (was %ld); AI generators back to 1, %d of 6 (they were move %08x, attack %08x, "
            "update %08x, aggro %08x, target %08x, nav %08x); camera shake back to 1, %d camera(s) (the first was %08x)%s",
            (int)n, a, client ? "" : " (no client)", b, c, d, used,
            aiN, ai[0], ai[1], ai[2], ai[3], ai[4], ai[5], camN, cam0, camOdd ? "; a list item unlike the generator left alone" : "");
    if (n <= 20) {
        if (fxSet) Log("seed pin: map start %d: the effects' generator back to 1 (it was %08x)", (int)n, fx0);
        else Log("seed pin: map start %d: no effects context yet (the effects' generator not set)", (int)n);
    }
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "seedpin.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) { Log("seed pin: seedpin.on not present, off"); return; }
    // the boot seed's code (13d1d5 mov ecx,[rip+..] = the boot QPC; 13d1e9 imul edx,ecx,0x41a7), the VSC seeder
    // (cbc2e0 imul eax,ecx,0x41a7), A (cb6ed1 call 136580; cb6ed6 imul edx,eax,0x41a7; cb6ee3 mov [1ac8030],edx) and B
    // (cb7858 call e544b0; cb785d sub rax,[1ad12a8]; cb7885 imul r11d,eax,0x41a7): the identity check of the addresses
    static const BYTE boot[] = { 0x8b,0x0d,0xcd,0x40,0x99,0x01 }, mul[] = { 0x69,0xd1,0xa7,0x41,0x00,0x00 },
                      vsc[] = { 0x69,0xc1,0xa7,0x41,0x00,0x00 }, listMul[] = { 0x69,0xd0,0xa7,0x41,0x00,0x00 },
                      shufSub[] = { 0x48,0x2b,0x05 }, shufMul[] = { 0x44,0x69,0xd8,0xa7,0x41,0x00,0x00 };
    // AI system byte checks: onMapLoad call before the map-start site (0x30de73 mov rcx,[0x1a9bde0]; call [rax+0xb8]),
    // onMapLoad body (0x35ee60..0x35ee8d: only writes the three +0x38 counters), constructors/draws for move (0x5e081f /
    // 0x51d1e2), attack (0x68d3ec / 0x50c2ba), and schedulers (0x9b6dd / 0x19a160); featured-zone day seed (0x754a90
    // call 0xe191b0, /86400 magic 0xc22e4507 at 0x754a97, imul 0x41a7 at 0x754aa4; on the Xbox build the two multiplies
    // are folded into imul 0x10d63af1 + ror 12: xDayMul).
    static const BYTE mapCall[] = { 0x48,0x8b,0x01,0xff,0x90,0xb8,0x00,0x00,0x00 },
                      mapLoad[] = { 0x48,0x8b,0x05,0x21,0x2a,0x70,0x01,0x48,0x8b,0x51,0x18,0x8b,0x40,0x24,0x89,0x42,0x38,
                                    0x48,0x8b,0x51,0x28,0x89,0x42,0x38,0x48,0x8b,0x41,0x38,0x48,0x8b,0x50,0x10,0x48,0x8b,
                                    0x05,0x01,0x2a,0x70,0x01,0x8b,0x48,0x24,0x89,0x4a,0x38,0xc3 },
                      moveNew[] = { 0xc7,0x43,0x70,0x01,0x00,0x00,0x00,0xc7,0x43,0x74,0x00,0x00,0x80,0x3f },
                      moveDraw[] = { 0x69,0x4f,0x70,0xa7,0x41,0x00,0x00 },
                      atkNew[] = { 0xc7,0x43,0x54,0x01,0x00,0x00,0x00,0xc7,0x43,0x58,0x00,0x00,0x80,0x3f },
                      atkDraw[] = { 0x41,0x69,0x47,0x54,0xa7,0x41,0x00,0x00 },
                      distNew[] = { 0xc7,0x43,0x30,0x01,0x00,0x00,0x00,0x48,0xc7,0x43,0x34,0x00,0x00,0x80,0x3f },
                      distDraw[] = { 0x69,0x46,0x30,0xa7,0x41,0x00,0x00 },
                      dayDiv[] = { 0xb8,0x07,0x45,0x2e,0xc2 }, dayMul[] = { 0x69,0xc2,0xa7,0x41,0x00,0x00 },
                      xDayMul[] = { 0x69,0xc2,0xf1,0x3a,0xd6,0x10, 0x33,0xd2, 0xc1,0xc8,0x0c },
                      // camera shake generator: constructor's 1 / 1.0f (0x593d0d), the draw (0x366c40) and the camera
                      // manager's list reads (0x354a40 begin: [rcx+0x20]->+0x20; 0x354a50 end: + count +0x10)
                      camNew[] = { 0xc7,0x43,0x20,0x01,0x00,0x00,0x00,0xc7,0x43,0x24,0x00,0x00,0x80,0x3f },
                      camDraw[] = { 0x69,0x02,0xa7,0x41,0x00,0x00 },
                      camBegin[] = { 0x48,0x8b,0x41,0x20,0x48,0x8b,0x40,0x20,0xc3 },
                      camEnd[] = { 0x48,0x8b,0x41,0x20,0x48,0x63,0x48,0x10,0x48,0x8b,0x40,0x20,0x48,0x8d,0x04,0xc8,0xc3 },
                      // VFX context generator: seed copy (0xa2c5a5 mov rax,[rbx+0xc4]), advance (0xa2c5b0 imul
                      // eax,[rbx+0xc4],0x41a7) and hand-over to a parentless particle context (0xa84e84 mov rax,[rbp+0xc4])
                      fxCopy[] = { 0x48,0x8b,0x83,0xc4,0x00,0x00,0x00 },
                      fxDraw[] = { 0x69,0x83,0xc4,0x00,0x00,0x00,0xa7,0x41,0x00,0x00 },
                      fxHand[] = { 0x48,0x8b,0x85,0xc4,0x00,0x00,0x00 };
    bool ok = false;
    if (Exe::steam) {
        ok = memcmp(base + 0x13d1d5, boot, sizeof(boot)) == 0 && memcmp(base + 0x13d1e9, mul, sizeof(mul)) == 0 &&
             memcmp(base + 0xcbc2e0, vsc, sizeof(vsc)) == 0 &&
             Exe::Calls(base, 0xcb6ed1, 0x136580) && memcmp(base + 0xcb6ed6, listMul, sizeof(listMul)) == 0 &&
             *(INT32*)(base + 0xcb6ee5) == (INT32)(0x1ac8030 - 0xcb6ee9) &&
             Exe::Calls(base, 0xcb7858, 0xe544b0) && memcmp(base + 0xcb785d, shufSub, sizeof(shufSub)) == 0 &&
             *(INT32*)(base + 0xcb7860) == (INT32)(0x1ad12a8 - 0xcb7864) &&
             memcmp(base + 0xcb7885, shufMul, sizeof(shufMul)) == 0 &&
             base[0x30de73] == 0x48 && base[0x30de74] == 0x8b && base[0x30de75] == 0x0d &&
             *(INT32*)(base + 0x30de76) == (INT32)(0x1a9bde0 - 0x30de7a) && memcmp(base + 0x30de7a, mapCall, sizeof(mapCall)) == 0 &&
             memcmp(base + 0x35ee60, mapLoad, sizeof(mapLoad)) == 0 &&
             memcmp(base + 0x5e081f, moveNew, sizeof(moveNew)) == 0 && memcmp(base + 0x51d1e2, moveDraw, sizeof(moveDraw)) == 0 &&
             memcmp(base + 0x68d3ec, atkNew, sizeof(atkNew)) == 0 && memcmp(base + 0x50c2ba, atkDraw, sizeof(atkDraw)) == 0 &&
             memcmp(base + 0x9b6dd, distNew, sizeof(distNew)) == 0 && memcmp(base + 0x19a160, distDraw, sizeof(distDraw)) == 0 &&
             Exe::Calls(base, 0x754a90, 0xe191b0) && memcmp(base + 0x754a97, dayDiv, sizeof(dayDiv)) == 0 &&
             memcmp(base + 0x754aa4, dayMul, sizeof(dayMul)) == 0 &&
             memcmp(base + 0x593d0d, camNew, sizeof(camNew)) == 0 && memcmp(base + 0x366c40, camDraw, sizeof(camDraw)) == 0 &&
             memcmp(base + 0x354a40, camBegin, sizeof(camBegin)) == 0 && memcmp(base + 0x354a50, camEnd, sizeof(camEnd)) == 0 &&
             memcmp(base + 0xa2c5a5, fxCopy, sizeof(fxCopy)) == 0 && memcmp(base + 0xa2c5b0, fxDraw, sizeof(fxDraw)) == 0 &&
             memcmp(base + 0xa84e84, fxHand, sizeof(fxHand)) == 0;
    } else if (Exe::xbox) {
        // Xbox build: every global through Exe::At; 0x136580 is inlined into igVscAccessListRandomNode (0xc8e540), which
        // calls QPC (0xe47440) directly at 0xc8e872; getIsFeatured (0x737050) folds the two imul 0x41a7 into one
        // imul 0x10d63af1 + ror 12; the CAISystem::onMapLoad call is at 0x2335ce with vcall slot +0xd0 (= Exe::Slot(0xb8)).
        // ripEq: the rel32 at site + dispOff (next instruction at site + nextOff) points at target, both translated.
        auto ripEq = [&](UINT32 site, UINT32 dispOff, UINT32 nextOff, UINT32 target) {
            UINT32 s = Exe::Rva(site), t = Exe::Rva(target);
            return s && t && *(INT32*)(base + s + dispOff) == (INT32)(t - (s + nextOff));
        };
        BYTE xMapCall[9];
        memcpy(xMapCall, mapCall, sizeof(xMapCall));
        *(UINT32*)(xMapCall + 5) = Exe::Slot(0xb8);
        BYTE* ml = Exe::At(base, 0x35ee60);
        bool mlOk = ml && memcmp(ml, mapLoad, 3) == 0 && ripEq(0x35ee60, 3, 7, 0x1a61888) &&
                    memcmp(ml + 7, mapLoad + 7, 28) == 0 && ripEq(0x35ee60, 35, 39, 0x1a61888) &&
                    memcmp(ml + 39, mapLoad + 39, 7) == 0;
        BYTE* bSite = Exe::At(base, 0x13d1d5);
        BYTE* mcSite = Exe::At(base, 0x30de73);
        BYTE* listCall = Exe::At(base, 0xcb6ed1);
        ok = Exe::At(base, 0x1a64690) && Exe::At(base, 0x1a1a920) && Exe::At(base, 0x1a1a918) &&
             Exe::At(base, 0x1ac8030) && Exe::At(base, 0x1a9bde0) && Exe::At(base, 0x1a890e0) &&
             Exe::At(base, 0x1a5b010) && Exe::At(base, 0x13a6a78) && Exe::At(base, 0x1ad12a8) &&
             Exe::At(base, 0x1ad12d8) && Exe::At(base, 0x1ad1318) &&
             bSite && bSite[0] == 0x8b && bSite[1] == 0x0d && ripEq(0x13d1d5, 2, 6, 0x1ad12a8) &&
             memcmp(Exe::AtZ(base, 0x13d1e9), mul, sizeof(mul)) == 0 &&
             memcmp(Exe::AtZ(base, 0xcbc2e0), vsc, sizeof(vsc)) == 0 &&
             listCall && Exe::Calls(base, 0xcb6ed1, 0xe544b0) &&
             memcmp(listCall + 5, shufSub, sizeof(shufSub)) == 0 && ripEq(0xcb6ed1, 8, 12, 0x1ad12a8) &&
             memcmp(Exe::AtZ(base, 0xcb6ed6), listMul, sizeof(listMul)) == 0 && ripEq(0xcb6ee5, 0, 4, 0x1ac8030) &&
             Exe::Calls(base, 0xcb7858, 0xe544b0) && memcmp(Exe::AtZ(base, 0xcb785d), shufSub, sizeof(shufSub)) == 0 &&
             ripEq(0xcb7860, 0, 4, 0x1ad12a8) && memcmp(Exe::AtZ(base, 0xcb7885), shufMul, sizeof(shufMul)) == 0 &&
             mcSite && mcSite[0] == 0x48 && mcSite[1] == 0x8b && mcSite[2] == 0x0d &&
             ripEq(0x30de73, 3, 7, 0x1a9bde0) && memcmp(mcSite + 7, xMapCall, sizeof(xMapCall)) == 0 && mlOk &&
             memcmp(Exe::AtZ(base, 0x5e081f), moveNew, sizeof(moveNew)) == 0 && memcmp(Exe::AtZ(base, 0x51d1e2), moveDraw, sizeof(moveDraw)) == 0 &&
             memcmp(Exe::AtZ(base, 0x68d3ec), atkNew, sizeof(atkNew)) == 0 && memcmp(Exe::AtZ(base, 0x50c2ba), atkDraw, sizeof(atkDraw)) == 0 &&
             memcmp(Exe::AtZ(base, 0x9b6dd), distNew, sizeof(distNew)) == 0 && memcmp(Exe::AtZ(base, 0x19a160), distDraw, sizeof(distDraw)) == 0 &&
             Exe::Calls(base, 0x754a90, 0xe191b0) && memcmp(Exe::AtZ(base, 0x754a97), dayDiv, sizeof(dayDiv)) == 0 &&
             memcmp(Exe::AtZ(base, 0x754aa4), xDayMul, sizeof(xDayMul)) == 0 &&
             memcmp(Exe::AtZ(base, 0x593d0d), camNew, sizeof(camNew)) == 0 && memcmp(Exe::AtZ(base, 0x366c40), camDraw, sizeof(camDraw)) == 0 &&
             memcmp(Exe::AtZ(base, 0x354a40), camBegin, sizeof(camBegin)) == 0 && memcmp(Exe::AtZ(base, 0x354a50), camEnd, sizeof(camEnd)) == 0 &&
             memcmp(Exe::AtZ(base, 0xa2c5a5), fxCopy, sizeof(fxCopy)) == 0 && memcmp(Exe::AtZ(base, 0xa2c5b0), fxDraw, sizeof(fxDraw)) == 0 &&
             memcmp(Exe::AtZ(base, 0xa84e84), fxHand, sizeof(fxHand)) == 0;
    }
    if (!ok) { Log("seed pin: the seed code differs from the one read: off"); return; }
    listRet = Exe::steam ? (UINT_PTR)(base + 0xcb6ed6) : (UINT_PTR)(Exe::At(base, 0xcb6ed1) + 5);
    shuffleRet = (UINT_PTR)Exe::At(base, 0xcb785d);
    dayRet = (UINT_PTR)Exe::At(base, 0x754a95);
    // (Xbox build: no elapsed-time hook, the list node's clock read is answered by Counter at its inlined QPC call)
    if ((Exe::steam && !DetourOn(base + 0x136580, (void*)Elapsed, (void**)&realElapsed, "seed pin: elapsed time 136580")) ||
        !DetourOn(Exe::At(base, 0xe544b0), (void*)Counter, (void**)&realCounter, "seed pin: QPC e544b0") ||
        !DetourOn(Exe::At(base, 0xe191b0), (void*)Day, (void**)&realDay, "seed pin: date to seconds e191b0")) {
        Log("seed pin: a hook failed: off");               // (all or nothing: half a pin would still split)
        return;
    }
    on = true;
    Log("seed pin: on (the game's random generators set to seed 1 at every map start, the AI system's six and the "
        "effects' to their fresh state, the script and featured-zone generators off the clock and the date; runs from SoundFreeze's map-start hook)");
}

}  // namespace SeedPin
