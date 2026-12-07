// Lets a held keyboard Jump speed up the Crash 1 level-end crate drop, as the held pad button does.
// The level end (VSC common_LevelEndScene_Manager_c) drops a crate every baseDropDelay (0.3 s), every heldDropDelay
// (0.15 s) while its speedUpButton is held; speedUpButton = 4 (XBUTTON_A). It queries the button through two script nodes:
// checkMinigameButtonInput_VSC (exe+0x6289c2: call 0x747140, edx = button) and startMinigameButtonListener_VSC
// (exe+0x637312: call 0x777830, r8d = button). Both pad mapping tables bind button 4 and button 24 (XBUTTON_JUMP) to the
// same pad button (exe+0x1a07b90: both code 5; exe+0x1a07f80: both code 4); neither keyboard table binds button 4
// (exe+0x1a5c560, the remappable one, binds 24 to Space; exe+0x1a07d50 is the fixed one), so no key can speed the drop up.
// Fix: button 4 queried at those two sites is queried as 24 (Jump): the same pad button as before, and the configured
// keyboard Jump key (including a remapped one). Two 5-byte call redirects to small stubs near the exe; registers and stack
// are passed through unchanged.
namespace TallyJumpFix {

static bool done = false;

static bool PatchCall(BYTE* site, BYTE* target) {
    INT64 dist = target - (site + 5);
    DWORD old = 0, disc = 0;
    if (dist != (INT32)dist || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *(INT32*)(site + 1) = (INT32)dist;
    VirtualProtect(site, 5, old, &disc);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || done) return;
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "tallyjump.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) return;
    done = true;
    //   exe+0x6289b6: lea r9,[rbp+0x38] | mov rcx,[rbp-0x20] | lea r8,[rbp-0x18] | exe+0x6289c2: call 0x747140
    //   exe+0x637309: mov [rsp+0x20],rcx | lea rcx,[rbp+0x67] | exe+0x637312: call 0x777830
    static const BYTE gCheck[17] = { 0x4c,0x8d,0x4d,0x38, 0x48,0x8b,0x4d,0xe0, 0x4c,0x8d,0x45,0xe8, 0xe8,0x79,0xe7,0x11,0x00 };
    static const BYTE gStart[14] = { 0x48,0x89,0x4c,0x24,0x20, 0x48,0x8d,0x4d,0x67, 0xe8,0x19,0x05,0x14,0x00 };
    // Xbox build: exe+0x610d6c: lea r9,[rsp+0x88] | mov rcx,[rsp+0x30] | lea r8,[rsp+0x38] | exe+0x610d7e: call 0x728e90
    // (edx = button, set as on Steam); exe+0x61e3f9: the same 9 bytes as Steam's | exe+0x61e402: call 0x75c510
    static const BYTE xCheck[18] = { 0x4c,0x8d,0x8c,0x24,0x88,0x00,0x00,0x00, 0x48,0x8b,0x4c,0x24,0x30, 0x4c,0x8d,0x44,0x24,0x38 };
    BYTE* checkArgs = Exe::At(base, 0x6289b6);
    BYTE* startArgs = Exe::At(base, 0x637309);
    BYTE* checkCall = Exe::At(base, 0x6289c2);
    BYTE* startCall = Exe::At(base, 0x637312);
    BYTE* checkFn = Exe::At(base, 0x747140);
    BYTE* startFn = Exe::At(base, 0x777830);
    bool ok = checkArgs && startArgs && checkCall && startCall && checkFn && startFn &&
              Exe::Calls(base, 0x6289c2, 0x747140) && Exe::Calls(base, 0x637312, 0x777830);
    if (ok && Exe::steam)
        ok = memcmp(checkArgs, gCheck, sizeof(gCheck)) == 0 && memcmp(startArgs, gStart, sizeof(gStart)) == 0;
    else if (ok)
        ok = memcmp(checkArgs, xCheck, sizeof(xCheck)) == 0 && checkArgs + sizeof(xCheck) == checkCall &&
             memcmp(startArgs, gStart, 9) == 0 && startArgs + 9 == startCall;
    if (!ok) {
        Log("tally jump fix: guard failed, nothing changed");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 d = 0x1000000; d < 0x70000000 && !stub; d += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("tally jump fix: no memory near the exe, nothing changed"); return; }

    // stub 1 (edx = button): cmp edx,4 | jne +5 | mov edx,24 | mov rax,checkFn (Steam 0x747140) | jmp rax
    BYTE* s1 = stub;
    BYTE* p = s1;
    *p++ = 0x83; *p++ = 0xFA; *p++ = 0x04;
    *p++ = 0x75; *p++ = 0x05;
    *p++ = 0xBA; *p++ = 0x18; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)checkFn; p += 8;
    *p++ = 0xFF; *p++ = 0xE0;
    // stub 2 (r8d = button): cmp r8d,4 | jne +6 | mov r8d,24 | mov rax,startFn (Steam 0x777830) | jmp rax
    BYTE* s2 = stub + 0x40;
    p = s2;
    *p++ = 0x41; *p++ = 0x83; *p++ = 0xF8; *p++ = 0x04;
    *p++ = 0x75; *p++ = 0x06;
    *p++ = 0x41; *p++ = 0xB8; *p++ = 0x18; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)startFn; p += 8;
    *p++ = 0xFF; *p++ = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), stub, 0x80);

    if (!PatchCall(checkCall, s1) || !PatchCall(startCall, s2)) {
        Log("tally jump fix: patch failed");
        return;
    }
    Log("tally jump fix: installed (the level-end box drop's button 4 asked as Jump 24: a held keyboard Jump speeds it up)");
}

}  // namespace TallyJumpFix
