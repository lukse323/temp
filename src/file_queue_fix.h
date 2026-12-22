// ---------------- rare crash a few seconds into a start: the level loader took a message that was not there yet ----------------
// Bug of the unmodified game, about 1 start in 100 to 300 here: an access violation at exe+0x997f7e or exe+0x9945ff while
// the first level loads. The loader thread (igStreamingChunkManager, exe+0x999cb0) gets its orders as messages from a
// queue. When it has nothing to do it asks how many messages there are (exe+0x999cfb) and, if any, takes one without
// waiting (exe+0x999d16). A sender raises that count first and releases the queue's semaphore a moment later
// (exe+0xe014a0: the count at e014c8, ReleaseSemaphore at e014d9). If the loader looks in between, the count says 1 and
// the take fails; the code goes on all the same with a message nobody filled in: no file, and the kind of the message
// before it, mostly "load". A job without a file lands in the loader's list and the next look at the list crashes.
// Fix: when the take fails, the loader asks for the count again and takes the message once it is there (exe+0x999d1d:
// the jump on failure goes to 0x999cf4 instead of 0x999dda; Xbox 0x9833fd, to 0x9833d4 instead of 0x9834ba).
// Put in before the loader thread runs: when the game opens MemoryConfiguration.igz, or at the first DXGI factory.
namespace FileQueueFix {

static volatile LONG done = 0;

static void Patch(const char* from) {
    if (!(Exe::steam || Exe::xbox) || done) return;
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || !Exe::CodeInPlace(base)) return;
    if (InterlockedCompareExchange(&done, 1, 0) != 0) return;
    // from the count (cf4) to the jump (d1d), the same in both builds but for the two calls' distances:
    //   mov rcx,[rbx+0xa0] | call count | test eax,eax | je +0x5e | mov rcx,[rbx+0xa0] | lea rdx,[rbp+0x20] | xor r8d,r8d |
    //   mov [rbp+0x20],r14 | call take | test eax,eax | jne +0xb7
    static const BYTE head[] = { 0x48,0x8b,0x8b,0xa0,0x00,0x00,0x00, 0xe8 };
    static const BYTE middle[] = { 0x85,0xc0, 0x74,0x5e, 0x48,0x8b,0x8b,0xa0,0x00,0x00,0x00, 0x48,0x8d,0x55,0x20,
                                   0x45,0x33,0xc0, 0x4c,0x89,0x75,0x20, 0xe8 };
    static const BYTE tail[] = { 0x85,0xc0, 0x0f,0x85,0xb7,0x00,0x00,0x00 };
    BYTE* p = base + (Exe::steam ? 0x999cf4 : 0x9833d4);
    BYTE* count = base + (Exe::steam ? 0xde7090 : 0xdd40d0);
    BYTE* take = base + (Exe::steam ? 0xe01c10 : 0xdf2b20);
    if (memcmp(p, head, sizeof(head)) != 0 || memcmp(p + 12, middle, sizeof(middle)) != 0 ||
        memcmp(p + 39, tail, sizeof(tail)) != 0 || p + 12 + *(const INT32*)(p + 8) != count ||
        p + 39 + *(const INT32*)(p + 35) != take) {
        Log("file queue: guard failed, nothing installed");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(p + 43, 4, PAGE_EXECUTE_READWRITE, &old)) { Log("file queue: VirtualProtect failed, nothing installed"); return; }
    *(INT32*)(p + 43) = -47;                            // jne back to p (the jump ends at p + 47)
    VirtualProtect(p + 43, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 47);
    Log("file queue: installed (the level loader looks again when a message is announced but not there yet, %s)", from);
}

}  // namespace FileQueueFix
