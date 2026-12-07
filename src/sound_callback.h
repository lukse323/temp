// ---------------- sound-finished script callbacks on the game's stepped clock ----------------
// A VSC script can wait for a sound to finish (playSound_v2_VSC's on-finished callback, stored at [CGameSoundInstance +
// 0xb8]). The engine decides "finished" by asking FMOD whether the channel still plays (exe+0xa26820), and FMOD runs on
// its own real-time thread, so the callback landed a varying number of game steps after the sound began (e.g. the Crash 3
// hub's portal buttons: 27 / 28 / 29 steps, the portal waking on different frames).
// For a sound that has a waiting callback and a known length, "still playing" is: the sound's own playback, run on the
// game's clock, has not reached its length. As FMOD does, the playback position starts at the start offset the engine gave
// FMOD (the start function's setPosition call at exe+0xa1fecb, caught per channel) and advances by the pitch the engine
// gives FMOD (exe+0xa23c20: [inst + 0x98] x the instance's pitch modifiers [inst + 0xa8]; see Pitch) times the game
// time passed. The game time is CSoundSystem's copy of the clock's stepped time ([sys + 0x1a0] = [CClock + 0x24], written
// at exe+0x324cc8 before each update; it stands still while paused), the start time the copy taken when the sound began
// ([inst + 0x4c], exe+0xa2028a), the length FMOD's own in milliseconds ([inst + 0x80], exe+0xa1fe90; 0 until a streamed
// sound has opened, then FMOD is asked as before). Every other sound, and every sound in the front end (whose one faded
// stopSound_VSC with a callback may sit on a looping sound that has played past its length), is asked of FMOD as before.
// Both places that ask are redirected, with the same registers (rcx = the channel, rbx = the instance, rsi = the system;
// the Xbox build's poll has the system in r14):
//   exe+0xa21fef in CSoundSystem::update (the poll; "not playing" -> exe+0xa220a2), and
//   exe+0xa19e9d in the instance's isPlaying (exe+0xa19e30, which exe+0xa220a2 asks again before it stops the sound and
//   calls back).
namespace SoundCallback {

typedef BYTE(__fastcall* IsPlayingFn)(void* channel);
typedef int(__fastcall* SetPositionFn)(void* channel, UINT32 ms);
static IsPlayingFn realIsPlaying = nullptr;
static SetPositionFn realSetPosition = nullptr;
static volatile LONG decided = 0;
// The front end (the main menu) asks FMOD as before: its one faded stopSound_VSC with a callback (Crash_Main_Menu_Game_Option)
// puts the callback on a sound that may have played past its length (a loop): "finished" by the length would cut its fade
// (the fade itself runs on the real clock, a21a90). No gameplay runs there. Set each picture by sim_tick.h (FrontEnd()).
static volatile bool frontEnd = false;

static SRWLOCK lock = SRWLOCK_INIT;
struct Offset { void* channel; UINT32 stamp, ms; };     // a start offset given to FMOD, by channel and start time
struct Play { BYTE* inst; UINT32 start, last; double ms; };   // a followed playback
static Offset offsets[32];
static Play plays[32];
static UINT32 offsetNext = 0, playNext = 0;

// a1fecb: the start function's setPosition (rcx = the channel, edx = ms; r8 = the sound system, put in by the stub from r13,
// r12 on the Xbox build)
static int __fastcall SetPositionAtStart(void* channel, UINT32 ms, BYTE* sys) {
    AcquireSRWLockExclusive(&lock);
    Offset& o = offsets[offsetNext++ & 31];
    o.channel = channel;
    o.stamp = sys ? *(UINT32*)(sys + 0x1a0) : 0;
    o.ms = ms;
    ReleaseSRWLockExclusive(&lock);
    return realSetPosition(channel, ms);
}

// The playback speed ratio the game gives FMOD for this instance: [inst + 0x98] = the sound descriptor's pitch as a ratio,
// 2^(((_pitch - 127) * 10 + random) / 1200) clamped to 0.25 .. 4 (exe+0xa20007..0xa2006e), times the instance's pitch
// modifiers [inst + 0xa8]. exe+0xa23ccd then multiplies by [inst + 0x38], the channel's default frequency in Hz (read at
// exe+0xa1fffa), and sets the product as the channel's frequency (exe+0xa27310); that factor is not part of the ratio.
static float Pitch(BYTE* inst) {
    float p = *(float*)(inst + 0x98);
    BYTE* mods = *(BYTE**)(inst + 0xa8);
    if (mods) {
        INT32 n = *(INT32*)(mods + 0x10);
        BYTE** items = *(BYTE***)(mods + 0x20);
        if (items && n > 0 && n <= 64)
            for (INT32 i = 0; i < n; i++)
                if (items[i]) p *= *(float*)(items[i] + 0x10);
    }
    return p > 0.0f && p < 16.0f ? p : 1.0f;
}

static BYTE __fastcall ChannelIsPlaying(void* channel, BYTE* inst, BYTE* sys) {
    if (!frontEnd && inst && sys && *(void**)(inst + 0xb8) != nullptr) {
        UINT32 lenMs = *(UINT32*)(inst + 0x80);
        if (lenMs > 0) {
            UINT32 start = *(UINT32*)(inst + 0x4c), now = *(UINT32*)(sys + 0x1a0);
            float pitch = Pitch(inst);
            AcquireSRWLockExclusive(&lock);
            Play* p = nullptr;
            for (int i = 0; i < 32 && !p; i++)
                if (plays[i].inst == inst && plays[i].start == start) p = &plays[i];
            if (!p) {                                       // first ask since it began: the offset FMOD was given
                p = &plays[playNext++ & 31];
                p->inst = inst;
                p->start = start;
                p->last = start;
                p->ms = 0.0;
                for (int i = 0; i < 32; i++)
                    if (offsets[i].channel == channel && offsets[i].stamp == start && offsets[i].ms < lenMs) p->ms = offsets[i].ms;
            }
            p->ms += (double)(UINT32)(now - p->last) * 1000.0 / 8192.0 * pitch;
            p->last = now;
            bool playing = p->ms < (double)lenMs;
            double at = p->ms;
            if (!playing) p->inst = nullptr;                // (done: the slot is free)
            ReleaseSRWLockExclusive(&lock);
            if (!playing && InterlockedIncrement(&decided) <= 20)
                Log("sound cb: a sound with a callback finished on the game's time: %u ms long, at %.1f ms, pitch %.3f, %u game units "
                    "since it began", lenMs, at, pitch, now - start);
            return playing ? 1 : 0;
        }
    }
    return realIsPlaying(channel);
}

static bool Hook(BYTE* site, BYTE* stub) {
    if (!site) return false;
    INT64 dist = stub - (site + 5);
    DWORD old = 0, discarded = 0;
    if (dist != (INT32)dist || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *(INT32*)(site + 1) = (INT32)dist;
    VirtualProtect(site, 5, old, &discarded);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "soundcb.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) { Log("sound cb: soundcb.on not present, off"); return; }
    //   a21fe2: mov rcx,[rbx+0x10] | test rcx,rcx | je a220a2 | a21fef: call a26820   (the poll)
    //   a22079: mov eax,[rsi+0x1a0] | sub eax,[rbx+0x4c]                               (rsi = the system, rbx = the instance)
    //   a19e3f: mov rbx,rdx | mov rsi,rcx ... a19e94: mov rcx,[rbx+0x10] | test rcx,rcx | je +9 | a19e9d: call a26820
    //   324cc8: mov ecx,[rbx+0x24] | mov [rax+0x1a0],ecx                                (the system's copy of the clock)
    //   a1fec5: mov edx,ecx | mov rcx,[rdi+0x10] | a1fecb: call a27400 (setPosition ms; r13 = the system since a1fc42)
    //   a20276: mov eax,[r13+0x1a0] ... a2028a: mov [rdi+0x4c],eax                      (the start time, same system)
    //   a23c37: movss xmm1,[rcx+0x98] ... a23ccd: mulss xmm1,[r9+0x38] | mov rcx,r11 | jmp a27310 (the pitch to FMOD)
    // Xbox build (same logic and fields, other registers):
    //   a034df: mov rcx,[rbx+0x10] | test rcx,rcx | je a035ca | a034ec: call a08480    (the poll in CSoundSystem::update
    //   a03250, which keeps the system in r14 from its start: mov r14,rcx at a03267, never written again)
    //   a03587: mov eax,[r14+0x1a0] | mov rdx,rbx | sub eax,[rbx+0x4c]                  (r14 = the system)
    //   9f9ebf / 9f9f0b / 9f9f14: isPlaying 9f9eb0 as on Steam (rbx = the instance, rsi = the system)
    //   24d3ec: the clock copy, the same bytes
    //   a01108: mov edx,ecx | mov rcx,[rsi+0x10] | a0110e: call a09050  (the start a00c40: rsi = the instance, r12 = the
    //   system from the getter at a00c65, as Steam's rdi / r13)
    //   a01773: mov eax,[r12+0x1a0] | a0177b: mov [rsi+0x4c],eax                        (the start time)
    //   a057e0 / a0586c: the pitch, the same bytes (the modifiers +0xa8 -> +0x10 count, +0x20 items, item +0x10 as on Steam)
    static const BYTE poll[] = { 0x48,0x8b,0x4b,0x10, 0x48,0x85,0xc9, 0x0f,0x84,0xb3,0x00,0x00,0x00 },
                      elapsed[] = { 0x8b,0x86,0xa0,0x01,0x00,0x00, 0x2b,0x43,0x4c },
                      askSetup[] = { 0x48,0x8b,0xda, 0x48,0x8b,0xf1 },
                      ask[] = { 0x48,0x8b,0x4b,0x10, 0x48,0x85,0xc9, 0x74,0x09 },
                      clockCopy[] = { 0x8b,0x4b,0x24, 0x89,0x88,0xa0,0x01,0x00,0x00 },
                      position[] = { 0x8b,0xd1, 0x48,0x8b,0x4f,0x10 },
                      startCopy[] = { 0x41,0x8b,0x85,0xa0,0x01,0x00,0x00 },
                      startStore[] = { 0x89,0x47,0x4c },
                      pitchBase[] = { 0xf3,0x0f,0x10,0x89,0x98,0x00,0x00,0x00 },
                      pitchLast[] = { 0xf3,0x41,0x0f,0x59,0x49,0x38, 0x49,0x8b,0xcb, 0xe9 };
    static const BYTE xPoll[] = { 0x48,0x8b,0x4b,0x10, 0x48,0x85,0xc9, 0x0f,0x84,0xde,0x00,0x00,0x00 },
                      xElapsed[] = { 0x41,0x8b,0x86,0xa0,0x01,0x00,0x00, 0x48,0x8b,0xd3, 0x2b,0x43,0x4c },
                      xPosition[] = { 0x8b,0xd1, 0x48,0x8b,0x4e,0x10 },
                      xStartCopy[] = { 0x41,0x8b,0x84,0x24,0xa0,0x01,0x00,0x00 },
                      xStartStore[] = { 0x89,0x46,0x4c };
    // each checked site: its Steam RVA, the bytes expected there on Steam and on the Xbox build
    struct Check { UINT32 rva; const BYTE* steamBytes; size_t steamLen; const BYTE* xboxBytes; size_t xboxLen; };
    const Check checks[] = {
        { 0xa21fe2, poll, sizeof(poll), xPoll, sizeof(xPoll) },
        { 0xa22079, elapsed, sizeof(elapsed), xElapsed, sizeof(xElapsed) },
        { 0xa19e3f, askSetup, sizeof(askSetup), askSetup, sizeof(askSetup) },
        { 0xa19e94, ask, sizeof(ask), ask, sizeof(ask) },
        { 0x324cc8, clockCopy, sizeof(clockCopy), clockCopy, sizeof(clockCopy) },
        { 0xa1fec5, position, sizeof(position), xPosition, sizeof(xPosition) },
        { 0xa20276, startCopy, sizeof(startCopy), xStartCopy, sizeof(xStartCopy) },
        { 0xa2028a, startStore, sizeof(startStore), xStartStore, sizeof(xStartStore) },
        { 0xa23c37, pitchBase, sizeof(pitchBase), pitchBase, sizeof(pitchBase) },
        { 0xa23ccd, pitchLast, sizeof(pitchLast), pitchLast, sizeof(pitchLast) },
    };
    bool same = Exe::Calls(base, 0xa21fef, 0xa26820) && Exe::Calls(base, 0xa19e9d, 0xa26820) &&
                Exe::Calls(base, 0xa1fecb, 0xa27400);
    for (const Check& c : checks) {
        BYTE* at = Exe::At(base, c.rva);
        if (!at || memcmp(at, Exe::xbox ? c.xboxBytes : c.steamBytes, Exe::xbox ? c.xboxLen : c.steamLen) != 0) same = false;
    }
    if (!same) {
        Log("sound cb: the sound code differs from the one read: off");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 d = 0x1000000; d < 0x70000000 && !stub; d += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - d, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("sound cb: no room for its stub near the game: off"); return; }
    BYTE* isPlayingFn = Exe::At(base, 0xa26820);
    BYTE* setPositionFn = Exe::At(base, 0xa27400);
    BYTE* pollSite = Exe::At(base, 0xa21fef);
    BYTE* askSite = Exe::At(base, 0xa19e9d);
    BYTE* startSite = Exe::At(base, 0xa1fecb);
    realIsPlaying = (IsPlayingFn)isPlayingFn;
    realSetPosition = (SetPositionFn)setPositionFn;
    BYTE* p = stub;                                     // the asks: rcx = the channel already; rdx = the instance, r8 = the system
    *p++ = 0x48; *p++ = 0x89; *p++ = 0xDA;              // mov rdx, rbx
    *p++ = 0x49; *p++ = 0x89; *p++ = 0xF0;              // mov r8, rsi
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)&ChannelIsPlaying; p += 8;
    *p++ = 0xFF; *p++ = 0xE0;                           // jmp rax
    BYTE* stub2 = stub + 0x40;                          // the start's setPosition: rcx, edx as they are; r8 = the system
    p = stub2;
    *p++ = 0x4D; *p++ = 0x89; *p++ = Exe::xbox ? 0xE0 : 0xE8;   // mov r8, r13 (Xbox build: mov r8, r12)
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)&SetPositionAtStart; p += 8;
    *p++ = 0xFF; *p++ = 0xE0;                           // jmp rax
    BYTE* pollStub = stub;                              // the poll: on Steam the same stub as the second ask (rsi = the system)
    if (Exe::xbox) {                                    // the Xbox build's poll has the system in r14
        pollStub = stub + 0xc0;
        p = pollStub;
        *p++ = 0x48; *p++ = 0x89; *p++ = 0xDA;          // mov rdx, rbx
        *p++ = 0x4D; *p++ = 0x89; *p++ = 0xF0;          // mov r8, r14
        *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)&ChannelIsPlaying; p += 8;
        *p++ = 0xFF; *p++ = 0xE0;                       // jmp rax
    }
    FlushInstructionCache(GetCurrentProcess(), stub, 0x100);
    if (!Hook(startSite, stub2)) { Log("sound cb: the start's offset could not be followed: off"); return; }
    if (!Hook(pollSite, pollStub)) {
        Hook(startSite, setPositionFn);
        Log("sound cb: the poll could not be written: off");
        return;
    }
    if (!Hook(askSite, stub)) {                         // (half would leave the late ones late: all back as it was)
        Hook(pollSite, isPlayingFn);
        Hook(startSite, setPositionFn);
        Log("sound cb: the second ask could not be written: off");
        return;
    }
    Log("sound cb: a sound with a script waiting for its end finishes on the game's time, from its start offset at its "
        "pitch (soundcb.on)");
}

}  // namespace SoundCallback
