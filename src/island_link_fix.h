// ---------------- burnt on landing: no freeze or crash when a touch takes Crash's body out in mid-step ----------------
// Bug of the unmodified game (Native Fortress and every other level with fire bowls): Crash lands on a fire bowl just as
// its flames come on and the game freezes, or closes. One physics step runs in stages: contacts are collected, then their
// events go to the game's scripts, then the solver runs and bodies in touch are joined into groups that fall asleep
// together. The contacts name bodies by their number in the list of awake bodies. The flames' touch event runs the burn
// script at once, and it takes Crash's body out of the world there and then (exe+0x10e64c0 -> 0x10e1650: the last body of
// the list moves into his number, the list gets one shorter), while the contact with the flames still carries his old
// number. Another body has that number now, and nothing comes of it, unless Crash was the last of the list: then the
// number lies past the end of the grouping's table (exe+0x11870f0, a union-find with one entry per awake body), which
// then reads and writes whatever memory follows it: an endless loop or an access violation.
// Fix: a contact whose number is past the end of the list belongs to a body that has left; it is not joined to anything.
// Every number inside the list goes through as before, so nothing else changes.
// The two calls that join the collected contacts: 1136d59 (one thread, the way this fix runs the physics) and 1136dec
// (the game's several threads); rcx = the table (+8 = its entries), edx / r8d = the two numbers.
namespace IslandLinkFix {

typedef void(__fastcall* LinkFn)(BYTE* table, INT32 a, INT32 b);
static LinkFn realLink = nullptr;
static volatile LONG dropped = 0;

static void __fastcall Link(BYTE* table, INT32 a, INT32 b) {
    const UINT32 entries = *(UINT32*)(table + 8);
    if ((UINT32)a < entries && (UINT32)b < entries) { realLink(table, a, b); return; }
    const LONG n = InterlockedIncrement(&dropped);
    if (n <= 5 || (n <= 1000 && n % 100 == 0))
        Log("island link: a contact with a body taken out in mid-step left out (numbers %d and %d of %u): the game would "
            "have frozen or crashed (%ld)", a, b, entries, n);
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
    // Steam 1136d30 / Xbox 11500d0: mov r8d,[rax+4] | mov edx,[rax] | mov rcx,[rbx] | call the link
    // Steam 1136da0 / Xbox 1150140: add edx,[rax] | add r8d,[rax+4] | mov rcx,[rdi] | call the link
    // the table's maker 1187070 / 11a0910: mov [rcx],rdx ... mov [rcx+8],r8d (the number of entries)
    static const BYTE one[] = { 0x44,0x8b,0x40,0x04, 0x8b,0x10, 0x48,0x8b,0x0b, 0xe8 };
    static const BYTE many[] = { 0x03,0x10, 0x44,0x03,0x40,0x04, 0x48,0x8b,0x0f, 0xe8 };
    static const BYTE count[] = { 0x44,0x89,0x41,0x08 };
    BYTE* siteOne = base + (Exe::steam ? 0x1136d59 : 0x11500f9);
    BYTE* siteMany = base + (Exe::steam ? 0x1136dec : 0x115018c);
    BYTE* link = base + (Exe::steam ? 0x11870f0 : 0x11a0990);
    BYTE* maker = base + (Exe::steam ? 0x1187083 : 0x11a0923);
    if (memcmp(siteOne - 9, one, sizeof(one)) != 0 || memcmp(siteMany - 9, many, sizeof(many)) != 0 ||
        memcmp(maker, count, sizeof(count)) != 0 || siteOne + 5 + *(const INT32*)(siteOne + 1) != link ||
        siteMany + 5 + *(const INT32*)(siteMany + 1) != link) {
        Log("island link: guard failed, nothing installed");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 d = 0x1000000; d < 0x70000000 && !stub; d += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("island link: no room for its stub near the game, nothing installed"); return; }
    realLink = (LinkFn)link;
    BYTE* p = stub;                                     // mov rax, function | jmp rax
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)&Link; p += 8;
    *p++ = 0xFF; *p++ = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), stub, 0x20);
    const bool a = Redirect(siteOne, stub), b = Redirect(siteMany, stub);
    Log(a && b ? "island link: installed (a contact with a body taken out in mid-step is left out: no freeze or crash "
                 "when Crash is burnt on landing)"
               : "island link: VirtualProtect failed (%d %d)", a, b);
}

}  // namespace IslandLinkFix
