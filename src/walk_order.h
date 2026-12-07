// ---------------- deterministic behavior state walk order ----------------
// The behavior state machine walk (exe+0x33e200) iterates hash tables keyed by heap pointers, so ASLR/heap layout
// changes the order in which state handlers enter, update, and exit across launches:
//  - pass 2 (0x33e342) iterates active state groups (table at holder+0xb0, group pointers at map+0x18), calling
//    exit (0x348520) and enter (0x33aec0) for each group's winner;
//  - pass 3 (0x33e670) iterates states (table at holder+0x20, state pointers at map+0x28), running exit or enter+update.
// Because an entity's state objects are constructed sequentially in a fixed order at load time, sorting occupied slots
// by their element pointer address produces a consistent traversal order across launches without needing state names.
// Hook: detours hash-map iterator begin (0xe45410) and next (0x5166c0), acting only when called from pass 2 (0x33e33d /
// 0x33e5bf) or pass 3 (0x33e663 / 0x33e736). Enumerates occupied slots into a local list, sorts by element address, and
// steps the game's iterator through that order (re-scanning if an element relocates mid-pass, skipping if removed).
// Guarded by prologues at 0xe45410 and 0x5166c0 and all four call sites in 0x33e200. On the Xbox build three of the four
// are inlined in the walk: those sites are patched to jump to stubs instead (see Install).
#include <algorithm>
namespace WalkOrder {

typedef void*(__fastcall* BeginFn)(BYTE*, BYTE*);
typedef void*(__fastcall* NextFn)(BYTE*);
typedef UINT64(__fastcall* SizeFn)(BYTE*);
static BeginFn realBegin = nullptr;
static NextFn realNext = nullptr;
static BYTE* base = nullptr;
static UINT_PTR pass2Begin = 0, pass2Next = 0, pass3Begin = 0, pass3Next = 0;
static bool orderOn = false;
// Descending address order (highest first) ensures landing preserves stick velocity and slide start uses pre-turn facing.
static const bool descending = true;
static volatile LONG sorted2 = 0, sorted3 = 0, moved = 0, gone = 0, told = 0, tooBig = 0;
static volatile LONG seen2 = 0, max2 = 0;               // pass 2 starts observed and maximum pass 2 slot count

static UINT32 Frame() {
    __try {
        BYTE* clock = *(BYTE**)Exe::AtZ(base, 0x1a61888);
        return clock ? *(UINT32*)(clock + 0x20) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}


static UINT32 Slots(BYTE* map) {                       // (map +0x20 & 0xfffffffffffff) / the element size, as e45410 counts
    UINT64 bytes = *(BYTE**)(map + 0x28) ? (*(UINT64*)(map + 0x20) & 0xfffffffffffffull) : 0;
    UINT64 elem = ((SizeFn)(*(void***)map)[Exe::Slot(0x100) / 8])(map);
    return elem ? (UINT32)(bytes / elem) : 0;
}


// ---- the fixed order (walkorder.on) ----
struct Run {                                            // one sorted pass in progress (passes can nest: another
    BYTE* iter; BYTE* map; int off; UINT32 n;           // holder's walk inside a handler)
    int count, pos;
    UINT32 idx[512];                                    // ample capacity for entity state tables (~150 states for Crash)
    BYTE* elem[512];
};
static thread_local Run runs[4];
static thread_local int nRuns = 0;

static Run* Find(BYTE* iter) {
    for (int i = nRuns - 1; i >= 0; i--) if (runs[i].iter == iter) return &runs[i];
    return nullptr;
}

static void Drop(Run* r) {                              // (the pass ended: remove it, keeping the others in place)
    int i = (int)(r - runs);
    for (int k = i; k + 1 < nRuns; k++) runs[k] = runs[k + 1];
    nRuns--;
}

// The run's next slot (its element found again if it moved), or Slots(map) at the end.
static UINT32 PlaceSlot(Run* r) {
    BYTE** arr = *(BYTE***)(r->map + r->off);
    while (r->pos < r->count) {
        UINT32 i = r->idx[r->pos];
        if (i < r->n && arr[i] == r->elem[r->pos]) return i;
        UINT32 n = Slots(r->map);
        arr = *(BYTE***)(r->map + r->off);
        UINT32 found = 0xffffffffu;
        for (UINT32 k = 0; k < n; k++) if (arr[k] == r->elem[r->pos]) { found = k; break; }
        if (found != 0xffffffffu) {
            InterlockedIncrement(&moved);
            if (InterlockedIncrement(&told) <= 20) Log("walk order: frame %u: an element moved inside a pass (slot %u -> %u)", Frame(), i, found);
            r->n = n;
            r->idx[r->pos] = found;
            return found;
        }
        InterlockedIncrement(&gone);
        if (InterlockedIncrement(&told) <= 20) Log("walk order: frame %u: an element left its table inside a pass: skipped", Frame());
        r->pos++;
    }
    return Slots(r->map);                               // (the end: iter.slot == the slot count)
}

// Point the game's iterator at the run's next slot, or at the end (iter.map == map and iter.slot == the slot count).
// Used by Steam's passes and the Xbox build's pass 3 begin.
static void Place(Run* r) {
    UINT32 s = PlaceSlot(r);
    if (r->pos >= r->count) *(BYTE**)r->iter = r->map;
    *(UINT32*)(r->iter + 8) = s;
}

// Enumerate the pass's occupied slots from the iterator copy iterSrc and sort them; the run is keyed by iterKey (the
// game's iterator). nullptr = the stock order (nesting too deep, a table too big, or fewer than 2 slots).
static Run* BuildSorted(BYTE* map, BYTE* iterKey, BYTE* iterSrc, int off, volatile LONG* counter) {
    if (nRuns >= 4) return nullptr;                     // (deeper nesting: the stock order)
    Run* r = &runs[nRuns];
    r->iter = iterKey; r->map = map; r->off = off; r->n = Slots(map); r->count = 0; r->pos = 0;
    __declspec(align(16)) BYTE it[32];
    memcpy(it, iterSrc, sizeof(it));
    BYTE** arr = *(BYTE***)(map + off);
    for (int guard = 0; guard < 4096; guard++) {
        if (*(BYTE**)it != map || *(UINT32*)(it + 8) >= r->n) break;
        if (r->count >= 512) { InterlockedIncrement(&tooBig); return nullptr; }    // (a table this big: the stock order)
        UINT32 i = *(UINT32*)(it + 8);
        r->idx[r->count] = i;
        r->elem[r->count] = arr[i];
        r->count++;
        realNext(it);
    }
    if (counter == &sorted2) {
        InterlockedIncrement(&seen2);
        if (r->count > max2) InterlockedExchange(&max2, r->count);
    }
    if (r->count < 2) return nullptr;                   // (nothing to order)
    // sort the slots by their element's address (insertion order of a few dozen: no allocation, stable)
    for (int a = 1; a < r->count; a++) {
        UINT32 i = r->idx[a]; BYTE* e = r->elem[a];
        int b = a - 1;
        while (b >= 0 && (descending ? (UINT_PTR)r->elem[b] < (UINT_PTR)e : (UINT_PTR)r->elem[b] > (UINT_PTR)e)) {
            r->idx[b + 1] = r->idx[b]; r->elem[b + 1] = r->elem[b]; b--;
        }
        r->idx[b + 1] = i; r->elem[b + 1] = e;
    }
    nRuns++;
    if (InterlockedIncrement(counter) % 3000 == 1 && counter == &sorted3)
        Log("walk order: frame %u: sorted passes 2 = %ld, 3 = %ld (this one %d slots); moved %ld, gone %ld, too big %ld; "
            "pass 2 starts seen %ld, its biggest table %ld", Frame(), sorted2, sorted3, r->count, moved, gone, tooBig, seen2, max2);
    return r;
}

static void StartSorted(BYTE* map, BYTE* iter, int off, volatile LONG* counter) {
    if (Run* r = BuildSorted(map, iter, iter, off, counter)) Place(r);
}

// Xbox build: pass 2's begin and next and pass 3's next are inlined in the walk (0x327910); stubs at those three sites
// and at pass 3's begin call (0x327ec4) call these helpers directly, with realBegin (0x10db30) / realNext (0x105270)
// and no detour on the shared map functions.
// Pass 2 begin: the stock begin into a local iterator, then the sorted run keyed by the game's iterator at [rbp-9];
// returns the first slot.
static UINT32 __fastcall XboxPass2Begin(BYTE* map, BYTE* iterKey) {
    __declspec(align(16)) BYTE it[32] = {};
    realBegin(map, it);
    UINT32 slot = *(UINT32*)(it + 8);
    __try {
        if (Run* old = Find(iterKey)) Drop(old);
        if (orderOn) {
            if (Run* r = BuildSorted(map, iterKey, it, 0x18, &sorted2)) slot = PlaceSlot(r);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&told) <= 20) Log("walk order: a read failed at a pass start: the stock order");
    }
    return slot;
}

// Pass 3 begin (a real call on the Xbox build too): as Begin does for Steam's pass 3.
static void* __fastcall XboxPass3Begin(BYTE* map, BYTE* iter) {
    void* res = realBegin(map, iter);
    __try {
        if (Run* old = Find(iter)) Drop(old);
        if (orderOn) StartSorted(map, iter, 0x28, &sorted3);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&told) <= 20) Log("walk order: a read failed at a pass start: the stock order");
    }
    return res;
}

// Pass 2 / pass 3 next: the run's next slot, or the stock next from the current slot when no run is in progress.
static UINT32 __fastcall XboxNext(BYTE* map, BYTE* iterKey, UINT32 curSlot) {
    if (orderOn) {
        if (Run* r = Find(iterKey)) {
            r->pos++;
            UINT32 s = PlaceSlot(r);
            if (r->pos >= r->count) Drop(r);
            return s;
        }
    }
    __declspec(align(16)) BYTE it[32] = {};
    *(BYTE**)it = map;
    *(UINT32*)(it + 8) = curSlot;
    realNext(it);
    return *(UINT32*)(it + 8);
}

// Write a 5-byte rel32 jmp (0xe9) or call (0xe8) at site.
static bool PatchRel5(BYTE* site, BYTE opcode, BYTE* target) {
    INT64 dist = target - (site + 5);
    DWORD old = 0, disc = 0;
    if (dist != (INT32)dist || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    site[0] = opcode;
    *(INT32*)(site + 1) = (INT32)dist;
    VirtualProtect(site, 5, old, &disc);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

static void* __fastcall Begin(BYTE* map, BYTE* iter) {
    void* res = realBegin(map, iter);
    UINT_PTR ret = (UINT_PTR)_ReturnAddress();
    if (ret != pass2Begin && ret != pass3Begin) return res;
    __try {
        if (Run* old = Find(iter)) Drop(old);           // (a pass left without reaching its end: forget it)
        if (orderOn) StartSorted(map, iter, ret == pass3Begin ? 0x28 : 0x18, ret == pass3Begin ? &sorted3 : &sorted2);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&told) <= 20) Log("walk order: a read failed at a pass start: the stock order");
    }
    return res;
}

static void* __fastcall Next(BYTE* iter) {
    UINT_PTR ret = (UINT_PTR)_ReturnAddress();
    if (orderOn && (ret == pass2Next || ret == pass3Next)) {
        if (Run* r = Find(iter)) {
            r->pos++;
            Place(r);
            if (r->pos >= r->count) Drop(r);
            return iter;
        }
    }
    return realNext(iter);
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    char dir[MAX_PATH], path[MAX_PATH];
    strcpy_s(dir, g_logPath);
    char* slash = strrchr(dir, '\\');
    if (slash) *(slash + 1) = 0;
    strcpy_s(path, dir);
    strcat_s(path, "walkorder.on");
    orderOn = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
    if (!orderOn) return;
    if (Exe::xbox) {
        // Xbox build: walk = 0x327910 (Steam 0x33e200), begin = 0x10db30 (e45410), next = 0x105270 (5166c0).
        // Pass 2 begin (0x327a62..0x327b1f), pass 2 next (0x327d9a..0x327e1d) and pass 3 next (0x3280c8..0x328186)
        // are inlined; pass 3 begin is call 0x10db30 at 0x327ec4.
        BYTE* walk = Exe::At(base, 0x33e200);
        BYTE* fnBeg = Exe::At(base, 0xe45410);
        BYTE* fnNxt = Exe::At(base, 0x5166c0);
        static const BYTE xBeg[] = { 0x48,0x89,0x5c,0x24,0x18, 0x55, 0x41,0x54, 0x41,0x55, 0x41,0x56, 0x41,0x57 };
        static const BYTE xNxt[] = { 0x40,0x53, 0x41,0x56, 0x41,0x57, 0x48,0x83,0xec,0x20, 0x4c,0x8b,0xf1 };
        static const BYTE xP2Beg[] = { 0x4d,0x8b,0xac,0x24,0xb0,0x00,0x00,0x00, 0x4c,0x89,0x6d,0xf7, 0x49,0x83,0x7d,0x28,0x00 };
        static const BYTE xP2Nxt[] = { 0x49,0x83,0x7d,0x28,0x00, 0x74,0x13, 0x49,0x8b,0x5d,0x20 };
        static const BYTE xP2Res[] = { 0x4c,0x8b,0x65,0x67, 0x44,0x8b,0xfe, 0x4c,0x89,0x7d,0x6f };
        static const BYTE xP3Pre[] = { 0x49,0x8b,0x4c,0x24,0x20 };
        static const BYTE xP3Post[] = { 0x4c,0x8b,0x75,0x07, 0x8b,0x75,0x0f, 0x49,0x8b,0x5c,0x24,0x20 };
        static const BYTE xP3Nxt[] = { 0x49,0x83,0x7e,0x28,0x00, 0x74,0x4c, 0x49,0x8b,0x5e,0x20 };
        if (!walk || !fnBeg || !fnNxt ||
            memcmp(fnBeg, xBeg, sizeof(xBeg)) != 0 || memcmp(fnNxt, xNxt, sizeof(xNxt)) != 0 ||
            memcmp(walk + 0x146, xP2Beg, sizeof(xP2Beg)) != 0 ||
            memcmp(walk + 0x48a, xP2Nxt, sizeof(xP2Nxt)) != 0 ||
            memcmp(walk + 0x50e, xP2Res, sizeof(xP2Res)) != 0 ||
            memcmp(walk + 0x5af, xP3Pre, sizeof(xP3Pre)) != 0 || !Exe::Calls(base, 0x33e663, 0xe45410) ||
            memcmp(walk + 0x5b9, xP3Post, sizeof(xP3Post)) != 0 ||
            memcmp(walk + 0x7b8, xP3Nxt, sizeof(xP3Nxt)) != 0) {
            Log("walk order: the Xbox code differs from the one read: off");
            return;
        }
        BYTE* stub = nullptr;
        for (INT64 d = 0x1000000; d < 0x70000000 && !stub; d += 0x1000000) {
            stub = (BYTE*)VirtualAlloc(base + d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (!stub) stub = (BYTE*)VirtualAlloc(base - d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        }
        if (!stub) { Log("walk order: no stub page near the exe: off"); return; }
        realBegin = (BeginFn)fnBeg;
        realNext = (NextFn)fnNxt;
        // s2b (+0x00): sub rsp,0x20 | mov rcx,r13 | lea rdx,[rbp-9] | call XboxPass2Begin | add rsp,0x20 |
        //              mov r15d,eax | mov [rbp+0x6f],r15 | jmp walk+0x210 (0x327b20)
        BYTE* s2b = stub + 0x00;
        BYTE* p = s2b;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 0x20;
        *p++ = 0x4c; *p++ = 0x89; *p++ = 0xe9;
        *p++ = 0x48; *p++ = 0x8d; *p++ = 0x55; *p++ = 0xf7;
        *p++ = 0x48; *p++ = 0xb8; *(UINT64*)p = (UINT64)&XboxPass2Begin; p += 8;
        *p++ = 0xff; *p++ = 0xd0;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 0x20;
        *p++ = 0x41; *p++ = 0x89; *p++ = 0xc7;
        *p++ = 0x4c; *p++ = 0x89; *p++ = 0x7d; *p++ = 0x6f;
        *p++ = 0x49; *p++ = 0xbb; *(UINT64*)p = (UINT64)(walk + 0x210); p += 8;
        *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;
        // s2n (+0x40): sub rsp,0x20 | mov rcx,r13 | lea rdx,[rbp-9] | mov r8d,r15d | call XboxNext | add rsp,0x20 |
        //              mov esi,eax | jmp walk+0x50e (0x327e1e)
        BYTE* s2n = stub + 0x40;
        p = s2n;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 0x20;
        *p++ = 0x4c; *p++ = 0x89; *p++ = 0xe9;
        *p++ = 0x48; *p++ = 0x8d; *p++ = 0x55; *p++ = 0xf7;
        *p++ = 0x45; *p++ = 0x89; *p++ = 0xf8;
        *p++ = 0x48; *p++ = 0xb8; *(UINT64*)p = (UINT64)&XboxNext; p += 8;
        *p++ = 0xff; *p++ = 0xd0;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 0x20;
        *p++ = 0x89; *p++ = 0xc6;
        *p++ = 0x49; *p++ = 0xbb; *(UINT64*)p = (UINT64)(walk + 0x50e); p += 8;
        *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;
        // s3b (+0x80): mov rax,XboxPass3Begin | jmp rax
        BYTE* s3b = stub + 0x80;
        p = s3b;
        *p++ = 0x48; *p++ = 0xb8; *(UINT64*)p = (UINT64)&XboxPass3Begin; p += 8;
        *p++ = 0xff; *p++ = 0xe0;
        // s3n (+0xc0): sub rsp,0x20 | mov rcx,r14 | lea rdx,[rbp+7] | mov r8d,esi | call XboxNext | add rsp,0x20 |
        //              mov esi,eax | jmp walk+0x5c0 (0x327ed0)
        BYTE* s3n = stub + 0xc0;
        p = s3n;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 0x20;
        *p++ = 0x4c; *p++ = 0x89; *p++ = 0xf1;
        *p++ = 0x48; *p++ = 0x8d; *p++ = 0x55; *p++ = 0x07;
        *p++ = 0x41; *p++ = 0x89; *p++ = 0xf0;
        *p++ = 0x48; *p++ = 0xb8; *(UINT64*)p = (UINT64)&XboxNext; p += 8;
        *p++ = 0xff; *p++ = 0xd0;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 0x20;
        *p++ = 0x89; *p++ = 0xc6;
        *p++ = 0x49; *p++ = 0xbb; *(UINT64*)p = (UINT64)(walk + 0x5c0); p += 8;
        *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;
        FlushInstructionCache(GetCurrentProcess(), stub, 0x100);
        if (!PatchRel5(walk + 0x152, 0xe9, s2b) || !PatchRel5(walk + 0x48a, 0xe9, s2n) ||
            !PatchRel5(walk + 0x5b4, 0xe8, s3b) || !PatchRel5(walk + 0x7b8, 0xe9, s3n)) {
            Log("walk order: a patch failed on Xbox: off");
            return;
        }
    } else {
        // e45410: mov [rsp+0x18],rbx | push rdi | push r12..r15; 5166c0: push rbx | push r12 | push r15 | sub rsp,0x20 |
        // mov r15,rcx. Pass 2 calls them at 33e33d / 33e5bf, pass 3 at 33e663 / 33e736 (the iterator at rbp-1 = {map, slot}).
        static const BYTE beg[] = { 0x48,0x89,0x5c,0x24,0x18, 0x57, 0x41,0x54, 0x41,0x55, 0x41,0x56, 0x41,0x57 };
        static const BYTE nxt[] = { 0x40,0x53, 0x41,0x54, 0x41,0x57, 0x48,0x83,0xec,0x20, 0x4c,0x8b,0xf9 };
        if (memcmp(base + 0xe45410, beg, sizeof(beg)) != 0 || memcmp(base + 0x5166c0, nxt, sizeof(nxt)) != 0 ||
            !Exe::Calls(base, 0x33e33d, 0xe45410) || !Exe::Calls(base, 0x33e5bf, 0x5166c0) ||
            !Exe::Calls(base, 0x33e663, 0xe45410) || !Exe::Calls(base, 0x33e736, 0x5166c0)) {
            Log("walk order: the code differs from the one read: off");
            return;
        }
        pass2Begin = (UINT_PTR)(base + 0x33e342); pass2Next = (UINT_PTR)(base + 0x33e5c4);
        pass3Begin = (UINT_PTR)(base + 0x33e668); pass3Next = (UINT_PTR)(base + 0x33e73b);
        if (!DetourOn(base + 0xe45410, (void*)Begin, (void**)&realBegin, "walk order: map begin e45410")) return;
        if (!DetourOn(base + 0x5166c0, (void*)Next, (void**)&realNext, "walk order: map next 5166c0")) { orderOn = false; }
    }
    if (orderOn) Log("walk order: on (the state walk's passes 2 and 3 in their elements' address order = the same every launch; %s)",
                     descending ? "highest address first" : "lowest address first");
}

}  // namespace WalkOrder
