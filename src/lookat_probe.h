// Prevents vertical look-at directions from snapping an entity's yaw to world 0.
// 0x47a2b0 turns an entity toward a direction vector: rcx = entity, rdx = float[3] direction (Z up),
// xmm2 = blend time (<= 0 for immediate), r9b = apply yaw, 5th arg (byte) = apply pitch.
// It computes yaw via atan2(dir.y, dir.x) (0xdbcac0). When called via 0x47a4d0 (target - position, used by
// lookAt2_VSC 0x2c9540 -> 0x760ac0) for a target directly above or below the entity (for example, the Makin' Waves
// rowboat rower looking at the next spline point straight beneath the seat on turnaround), the horizontal component
// is zero and atan2 returns world yaw 0 for one simulation step.
// Hook: if yaw is requested and hypot(dir.x, dir.y) < 0.001, forward the call with yaw=0 so the entity keeps its
// current yaw while pitch still updates. Guarded by the 18-byte prologue at exe+0x47a2b0 (16 bytes on the Xbox build).
namespace LookAtProbe {

typedef void(__fastcall* TurnFn)(BYTE*, const float*, float, BYTE, BYTE);
static TurnFn realTurn = nullptr;
static BYTE* base = nullptr;
static bool keep = false;


static void __fastcall Turn(BYTE* ent, const float* dir, float time, BYTE yaw, BYTE pitch) {
    float d[3] = { 0, 0, 0 };
    bool readable = true;
    __try { d[0] = dir[0]; d[1] = dir[1]; d[2] = dir[2]; } __except (EXCEPTION_EXECUTE_HANDLER) { readable = false; }
    float horizontal = sqrtf(d[0] * d[0] + d[1] * d[1]);
    bool isFlat = readable && yaw && horizontal < 0.001f;
    BYTE useYaw = yaw;
    if (isFlat && keep) useYaw = 0;
    realTurn(ent, dir, time, useYaw, pitch);
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || realTurn) return;
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "lookatkeep.on");
    keep = GetFileAttributesA(flag) != INVALID_FILE_ATTRIBUTES;
    if (!keep) return;
    // mov rax, rsp | mov [rax+0x10], rbx | mov [rax+0x18], rbp | mov [rax+0x20], rsi | push r14 | (sub rsp, ...)
    // Xbox (0x455340): test rcx,rcx | je +0x24e | mov rax,rsp | push rsi | push rdi | push r14 (same 5-argument signature)
    static const BYTE kStart[18] = { 0x48,0x8b,0xc4, 0x48,0x89,0x58,0x10, 0x48,0x89,0x68,0x18, 0x48,0x89,0x70,0x20, 0x41,0x56, 0x48 };
    static const BYTE kStartXbox[16] = { 0x48,0x85,0xc9, 0x0f,0x84,0x4e,0x02,0x00,0x00, 0x48,0x8b,0xc4, 0x56, 0x57, 0x41,0x56 };
    BYTE* target = Exe::At(base, 0x47a2b0);
    if (!target || memcmp(target, Exe::xbox ? kStartXbox : kStart, Exe::xbox ? sizeof(kStartXbox) : sizeof(kStart)) != 0) {
        Log("look-at turn: guard failed at exe+%x, nothing installed", (unsigned)(target - base));
        return;
    }
    if (DetourOn(target, (void*)Turn, (void**)&realTurn, "the look-at turn (0x47a2b0)"))
        Log("look-at turn: installed at exe+%x (%s%s)", (unsigned)(target - base),
            keep ? "a yaw turn to a direction without a horizontal part keeps the yaw" : "the game's own turn",
            ""
            );
}

}  // namespace LookAtProbe
