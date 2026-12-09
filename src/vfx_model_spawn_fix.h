// Runs CVfxDrawModelOperator::update for newly spawned particles even when their first-step dt is 0.
// A bug of the unmodified game exposed by exact frame pacing (e.g. Tiny Tiger's Hover_Arcs propulsion rings):
// CVfxDrawModelOperator::spawn (Steam exe+0x2e0130) creates a CRigidModelInstance at the raw spawn transform
// and adds it to the scene without applying the particle's color curve (leaving the material's default white
// ig_color_value = (1, 1, 1, 1) and unscaled spawn pose). The particle's color curve (igVfxColorCurveOperator,
// exe+0xa30500) and size curve are applied in the update stack, and CVfxDrawModelOperator::update (Steam
// exe+0x2e5e20, Xbox exe+0x206d90) commits them to the model instance via render command 0x405 (exe+0x2d61d0
// -> exe+0x30fbe0).
// However, CVfxDrawModelOperator::update has an early-out at the top: `if (fabsf(opCtx->dt) <= 5e-7f) return;`
// (Steam exe+0x2e5e61: jae 0x2e6021; Xbox exe+0x206dca: jae 0x2070b0). When a non-looping primitive spawns a
// particle right on an effect loop-wrap boundary (igVfxPrimitive::spawnParticles exe+0xaa6191..0xaa61fb ->
// exe+0xa2dc59..0xa2dc80), the quantized initial age `particle->elapsed` truncates to 0 whenever the post-wrap
// loop clock lands on 0 or 1 unit (out of 8192/s). On that particle's first update, igVfxOperatorPrimitive
// sets opCtx->dt ([opCtx+0x3dc]) = particle->elapsed / 8192.0f = 0.0f while the newly-spawned flag bit 3
// ([particle+0x10] & 8, set at exe+0xa2dc96 and cleared at exe+0xaaff2f after the first update) is still set.
// igVfxColorCurveOperator::update writes the t=0 color (alpha=0) into opCtx->state+0x40, but
// CVfxDrawModelOperator::update returns early on dt==0 and never enqueues command 0x405, leaving the newborn
// model rendered for one full frame at raw spawn pose with default (1, 1, 1, 1) pure white.
// Fix: at the zero-dt branch in CVfxDrawModelOperator::update, only take the early return when the particle is
// NOT newly spawned (([opCtx+0x390] == null) or (([particle+0x10] & 8) == 0)). Existing particles paused at
// dt==0 still skip command 0x405 as before; newly spawned particles with dt==0 run their initial update once so
// their t=0 color, alpha, and transform are committed. Visual only: no game clock, gameplay state, or RNG
// draw is changed.
namespace VfxModelSpawnFix {

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || !(Exe::steam || Exe::xbox)) return;
    char flagPath[MAX_PATH];
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "vfxmodelspawn.on");
    if (GetFileAttributesA(flagPath) == INVALID_FILE_ATTRIBUTES) {
        Log("vfx model spawn fix: vfxmodelspawn.on not present at start, nothing installed");
        return;
    }
    // Steam CVfxDrawModelOperator::update (0x2e5e20), opCtx in rdi:
    //   0x2e5e3b: call 0xa36250 | movss xmm0,[rdi+0x3dc] | movss xmm7,[rip+0x10c05b4] (5e-7f) |
    //             cvtps2pd xmm0,xmm0 | andps xmm0,[rip+0x10c0916] | cvtpd2ps xmm1,xmm0 |
    //             comiss xmm7,xmm1 | 0x2e5e61: jae 0x2e6021 (6 bytes) -> continue 0x2e5e67
    static const BYTE steamGuard[44] = {
        0xE8, 0x10, 0x04, 0x75, 0x00,
        0xF3, 0x0F, 0x10, 0x87, 0xDC, 0x03, 0x00, 0x00,
        0xF3, 0x0F, 0x10, 0x3D, 0xB4, 0x05, 0x0C, 0x01,
        0x0F, 0x5A, 0xC0,
        0x0F, 0x54, 0x05, 0x16, 0x09, 0x0C, 0x01,
        0x66, 0x0F, 0x5A, 0xC8,
        0x0F, 0x2F, 0xF9,
        0x0F, 0x83, 0xBA, 0x01, 0x00, 0x00
    };
    // Xbox CVfxDrawModelOperator::update (0x206d90), opCtx in rsi:
    //   0x206dab: call 0xa16e90 | movss xmm0,[rsi+0x3dc] | andps xmm0,[rip+0x16d9501] |
    //             movss xmm7,[rip+0x119d46d] (5e-7f) | comiss xmm7,xmm0 |
    //             0x206dca: jae 0x2070b0 (6 bytes) -> continue 0x206dd0
    static const BYTE xboxGuard[37] = {
        0xE8, 0xE0, 0x00, 0x81, 0x00,
        0xF3, 0x0F, 0x10, 0x86, 0xDC, 0x03, 0x00, 0x00,
        0x0F, 0x54, 0x05, 0x01, 0x95, 0x6D, 0x01,
        0xF3, 0x0F, 0x10, 0x3D, 0x6D, 0xD4, 0x19, 0x01,
        0x0F, 0x2F, 0xF8,
        0x0F, 0x83, 0xE0, 0x02, 0x00, 0x00
    };
    BYTE* guardAddr = Exe::steam ? (base + 0x2e5e3b) : (base + 0x206dab);
    BYTE* site      = Exe::steam ? (base + 0x2e5e61) : (base + 0x206dca);
    BYTE* contTarget = site + 6;
    BYTE* exitTarget = Exe::steam ? (base + 0x2e6021) : (base + 0x2070b0);
    bool ok = Exe::steam
        ? (memcmp(guardAddr, steamGuard, sizeof(steamGuard)) == 0)
        : (memcmp(guardAddr, xboxGuard, sizeof(xboxGuard)) == 0);
    if (!ok) {
        Log("vfx model spawn fix: guard failed, nothing installed");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 delta = 0x1000000; delta < 0x70000000 && !stub; delta += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) {
        Log("vfx model spawn fix: no stub allocation, nothing installed");
        return;
    }
    // rax and EFLAGS are dead at both contTarget and exitTarget; xmm7 (5e-7f) is preserved.
    //   +0:  jb +0x17                    -> +25 (contTarget: |dt| > 5e-7 or NaN, exact complement of jae)
    //   +2:  mov rax, [rdi/rsi + 0x390]  (opCtx->particle)
    //   +9:  test rax, rax
    //   +12: je +0x06                    -> +20 (exitTarget)
    //   +14: test byte ptr [rax + 0x10], 8  (newly-spawned particle flag)
    //   +18: jne +0x05                   -> +25 (contTarget: run first update to commit t=0 color & transform)
    //   +20: jmp exitTarget
    //   +25: jmp contTarget
    INT64 relExit = exitTarget - (stub + 25);
    INT64 relCont = contTarget - (stub + 30);
    INT64 relSite = stub - (site + 5);
    if (relExit != (INT32)relExit || relCont != (INT32)relCont || relSite != (INT32)relSite) {
        VirtualFree(stub, 0, MEM_RELEASE);
        Log("vfx model spawn fix: stub out of 32-bit jump range, nothing installed");
        return;
    }
    BYTE* p = stub;
    *p++ = 0x72; *p++ = 0x17;                                                  // jb +0x17 (+25)
    *p++ = 0x48; *p++ = 0x8B; *p++ = Exe::steam ? 0x87 : 0x86;                 // mov rax, [rdi/rsi + 0x390]
    *p++ = 0x90; *p++ = 0x03; *p++ = 0x00; *p++ = 0x00;
    *p++ = 0x48; *p++ = 0x85; *p++ = 0xC0;                                     // test rax, rax
    *p++ = 0x74; *p++ = 0x06;                                                  // je +0x06 (+20)
    *p++ = 0xF6; *p++ = 0x40; *p++ = 0x10; *p++ = 0x08;                        // test byte ptr [rax + 0x10], 8
    *p++ = 0x75; *p++ = 0x05;                                                  // jne +0x05 (+25)
    *p++ = 0xE9; *(INT32*)p = (INT32)relExit; p += 4;                          // jmp exitTarget
    *p++ = 0xE9; *(INT32*)p = (INT32)relCont; p += 4;                          // jmp contTarget
    FlushInstructionCache(GetCurrentProcess(), stub, p - stub);
    DWORD old = 0;
    if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        Log("vfx model spawn fix: VirtualProtect failed, nothing installed");
        return;
    }
    site[0] = 0xE9; *(INT32*)(site + 1) = (INT32)relSite;                      // jmp stub
    site[5] = 0x90;                                                            // nop
    VirtualProtect(site, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 6);
    Log("vfx model spawn fix: installed at exe+%x (newly spawned VFX models run first update even at dt=0)",
        (unsigned)(site - base));
}

}  // namespace VfxModelSpawnFix
