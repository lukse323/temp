// ---------------- start screen: the wait loop checks every 1 ms instead of every 1/30 s ----------------
// Halves the freeze about 14 s after the first picture (the start screen, every launch; 67 ms -> ~33 ms, the rest is the
// game making a texture for the next screen). The front end (exe+0x30d560, called from the flow update exe+0x309610)
// runs a modal loop, exe+0x1a9f20, on the main thread: it updates the input / player setup, sleeps xmm6 seconds through
// the game's Sleep wrapper (exe+0xe0d980, Sleep(s * 1000)) and asks exe+0x193400 whether the setup is done; nothing is
// drawn meanwhile. xmm6 is loaded once at exe+0x1aa06d from the constant 1/30 (exe+0x13e69d4, shared with other code);
// the loop always ran twice: 2 x 33 ms. Patch: that one load reads the game's own 0.001 constant (exe+0x13e0c4c)
// instead, so the loop ends as soon as the setup is done. Only this load changes; the shared 1/30 and every other
// reader of it stay. Guarded by the 8 bytes of the load and both constants' values.
namespace TitleWait {

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    // Steam 1aa06d / Xbox 19c729: movss xmm6, dword ptr [rip + disp] (-> 1/30), the next instruction 8 bytes on;
    // the game's own 0.001: Steam 0x13e0c4c, Xbox 0x13e0abc. (Xbox: the same loop, 0x19c5c0, its sleep call 0x19ca50.)
    static const BYTE code[8] = { 0xF3,0x0F,0x10,0x35, 0x5F,0xC9,0x23,0x01 };
    static const BYTE xCode[8] = { 0xF3,0x0F,0x10,0x35, 0x13,0xA1,0x24,0x01 };
    if (!Exe::steam && !Exe::xbox) { Log("title wait: unknown build, nothing installed"); return; }
    const UINT32 siteRva = Exe::steam ? 0x1aa06d : 0x19c729;
    const UINT32 oneMsRva = Exe::steam ? 0x13e0c4c : 0x13e0abc;
    const UINT32 thirtiethRva = Exe::steam ? 0x13e69d4 : 0x13e6844;
    BYTE* site = base + siteRva;
    if (memcmp(site, Exe::steam ? code : xCode, 8) != 0 || *(const float*)(base + oneMsRva) != 0.001f ||
        *(const float*)(base + thirtiethRva) != 1.0f / 30.0f) {
        Log("title wait: guard failed, nothing installed");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(site + 4, 4, PAGE_EXECUTE_READWRITE, &old)) { Log("title wait: VirtualProtect failed"); return; }
    *(INT32*)(site + 4) = (INT32)(oneMsRva - (siteRva + 8));
    VirtualProtect(site + 4, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 8);
    Log("title wait: installed (the start screen's wait loop sleeps 1 ms steps instead of 1/30 s)");
}

}  // namespace TitleWait
