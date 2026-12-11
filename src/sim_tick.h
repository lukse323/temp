// ---------------- 60 Hz fixed-rate simulation with high-framerate interpolated rendering ----------------
// The main loop (exe+0x27c80) executes `Sleep(1); call exe+0x169b90(CClient)` at exe+0x27ca3.
// exe+0x169b90 runs a full frame (clock, loading, input, actors, animation, physics, camera, sound, and five
// CRender draw stages), tying simulation behavior to the rendered frame rate.
//
// Hook: redirects the call at exe+0x27ca3 to Frame(). Above 60 FPS during active gameplay (clock+0x2c == 0,
// clock+0x38 == 0, not front end), each loop iteration is either:
//   - a simulation TICK (when a 1/60 s boundary of the 8192 Hz game clock has elapsed): runs exe+0x169b90 with
//     clock+0x38 set to the integer-tick 60 Hz step (136 or 137 / 8192 s, accumulating exact 8192/60 boundaries);
//   - a DRAW-ONLY iteration otherwise: re-submits per-frame draw lists (effects, GUI, visual data, wind, waves,
//     movies) and runs the five CRender draw stages using interpolated camera, model, bone, debris, bolt,
//     physics-particle, and visual-data state computed for the frame's timestamp, restoring simulation state
//     before the next tick so gameplay logic never observes interpolated values.
// While paused, loading, in the front end (StartScreen), under an engine-imposed fixed step, or with Uncapped
// Physics active above 60 FPS (g_uncappedPhysics = 1), exe+0x169b90 runs directly; at 20..60 FPS caps, even-timing
// supplies exact 1/cap integer-unit steps via clock+0x38.
//
// Bitmask layout (mask = kNoFileMask, mask2 = kNoFileMask2; always interpolating one step behind):
//   mask:
//          1/2/4  re-submit effects, GUI, and visual data on draw-only frames
//             64  interpolate camera matrices (CCameraSystem)
//            512  interpolate entity model transforms (EntityModel)
//           1024  interpolate skinned model blend/bone matrices (WritePose)
//           2048  interpolate one step behind (no motion extrapolation)
//           4096  advance VFX per rendered frame (TickVfxBegin / TickVfxPhase / Submit)
//          32768  advance GUI per rendered frame (TickGui / Submit)
//          65536  advance shader clock (clock+0x24) per rendered frame
//         524288  run VFX timed emitters (0xab1670) on simulation ticks only (not set in kNoFileMask)
//        1048576  independent accumulator for VFX phase 2 (Phase2AtTick / Phase2Share)
//        2097152  update paused game dt (clock+0x28) from real frame delta so pause-menu VFX run at real time
//       4194304/8388608/16777216/33554432/67108864  place tick frames at tick entry time for even pacing
//      134217728  interpolate crate debris models and skinned debris bones (DebrisModel / DebrisSkinned)
//      268435456  interpolate VFX bolt point transforms (BoltMatrix)
//      536870912  advance foliage wind per rendered frame while scaling per-call gust probability (Winds)
//     1073741824  interpolate physics-body VFX particles (ShapeMatrix)
//     2147483648  separate camera shake from view interpolation and overlay smoothly (CameraShake)
//   mask2:
//              1  advance ocean wave shader time per rendered frame (WavePoolBundle / WavesAt)
//            2/8  high-framerate interpolated HUD Wumpa / "?" crate sheets (hud_sheets.h)
//             16  quantize VFX time steps to whole 1/8192 s clock units (Whole)
//             32  give newly spawned VFX instances a full 1/60 s initial update (EffectInstance)
//             64  re-queue active Bink movies on draw-only frames (MoviesAgain)
//            128  interpolate bones of non-entity animated models such as cutscene actors (AnimRequest)
//            256  sync VFX model animation dt subtraction with stage-0 shader clock delta (ModelDtAt)
//            512  skip blending individual skin matrices that scale-hide or rotate >90 deg in one tick (TickOwn)
//           1024  treat models with >=4 skin matrices rotating >90 deg in one tick as pose cuts (TurnedAround)
//           2048  interpolate ground/water-vehicle/land-vehicle VFX bolts (SpecialBoltTake)
//           4096  interpolate CVisualDataManager exposure/fog/color block per rendered frame (BlendVisual)
//           8192  advance CBoxLight UV animation sheets by per-frame delta (BoxSheetAdvance)
//          16384  gate water-ripple render passes to run on simulation ticks only (WaterGate)
//          32768  advance VFX phase 2 to tick entry time with no minimum floor when bit 32 is active
//          65536  interpolate self-matrix VFX bolts such as the biplane crosshair (BoltTake)
//         131072  use the engine's 75000 u/s bolt teleport threshold with continuity check (SomewhereElse)
//         262144  lend the tick frame's interpolated camera to VFX phase 2 (LendTickCameras)
//         524288  start the effects asked for between ticks on the next tick, as at 60 (Starts / MidEmitters)
//        4194304  even-step timing (20..60 FPS caps, fixed-step loading, settle after loads/hitches, RTSS caps)
//       16777216  high-framerate interpolated underwater caustic sheet (caustic_sheet.h)
//     2147483648  interpolate camera in world space (SLERP rotation + linear position) before rebuilding view/VP
namespace SimTick {

typedef bool (*FrameFn)(void* client);
typedef void (*StageFn)(void* render);
typedef void (*FirstStageFn)(void* render, bool one);
typedef bool (*WindowFlagFn)(void* render);
typedef UINT64 (*CounterFn)();

const double kStep = 8192.0 / 60.0;      // clock ticks per 1/60 s

static BYTE* base = nullptr;
static FrameFn realFrame = nullptr;      // exe+0x169b90
static char flagPath[MAX_PATH] = { 0 };
static UINT32 mask2 = 0;                 // secondary interpolation bitmask (kNoFileMask2)
static bool on = false;
static UINT32 mask = 7;
static ULONGLONG flagChecked = 0, told = 0;
static bool gated = false;               // the iteration before was a tick or a draw-only one
static INT64 lastStep = 0;               // number of the boundary the last tick went up to
static bool keepRunning = true;          // what the last frame returned
static LONG ticks = 0, draws = 0, natives = 0, late = 0, toldTicks = 0;
static int shortLived = 0;               // above 0: a tick is in its effects' or its GUI's update (see AnimRequest)

// The game's own time stamp, 8192 per second, as CClock::update makes it (exe+0x16a54b..16ad2e).
static UINT32 GameTime() {
    UINT64 t = ((CounterFn)(Exe::AtZ(base, 0xe544b0)))() - *(UINT64*)(Exe::AtZ(base, 0x1ad12a8));
    t >>= (BYTE)*(UINT64*)(Exe::AtZ(base, 0x1ad1318));
    t <<= 13;
    UINT64 d = *(UINT64*)(Exe::AtZ(base, 0x1ad12d8));
    return d ? (UINT32)(t / d) : 0;
}

// Re-submits per-frame draw lists on draw-only iterations (the final draw stage clears the lists filled during
// update, so omitting this causes HUD, shadows, effects, and visual data to flicker). Follows the engine's paused
// update sequence (exe+0x169e97..0x16a6fa): VFX begin (0x316b50), VFX phase 1 (0x30e930, false), CGuiManager::update,
// VFX phase 2 (0x30e930, true), and CVisualDataManager::update (guarded by visual+0x30, cleared at 0x16a4f1).
// With mask 4096, VFX advance by the elapsed per-frame time up to the next tick boundary, and the tick's own VFX
// calls (exe+0x16a0b2, 0x16a0c5, 0x16a290) receive the remainder of the step so cumulative VFX time matches 60 Hz.
typedef void (*VfxBeginFn)(void* vfx, bool one);
typedef void (*VfxPhaseFn)(void* vfx, UINT32 minusOne, bool second);
static double stepTime = 0;              // the boundary the last tick went up to, in the game's time
static double effectsTime = 0;           // the game time the effects have been taken to
static float effectsStep = -1.0f;        // seconds a tick's own effect calls are to see; below 0: the clock's own
static LONG effectTicks = 0;

static void RestoreCameras();

static void TickVfxBegin(void* vfx, bool one) {
    BYTE* clock = *(BYTE**)(Exe::AtZ(base, 0x1a61888));
    bool swap = effectsStep >= 0.0f && clock;
    float kept = swap ? *(float*)(clock + 0x28) : 0.0f;
    if (swap) *(float*)(clock + 0x28) = effectsStep;
    shortLived++;
    ((VfxBeginFn)(Exe::AtZ(base, 0x316b50)))(vfx, one);
    shortLived--;
    if (swap) *(float*)(clock + 0x28) = kept;
}

// VFX update (0x30e930): when its 2nd argument is >= 0 it uses that dt directly (0x30ecba); when < 0 (-1.0f) it
// reads the clock (0x30ecc4..0x30ed10). Phase 2 reads phase 1's dt from context+0xcc (stored by 0xaa5540, read at
// 0x30ed68). Mask 1048576 tracks phase 2 on its own accumulator so phase 2 receives an exact 1/60 s total per tick
// distributed evenly across the tick and intermediate frames (avoiding double-stepping or near-zero dt artifacts).
const double kPhase2Floor = 0.005 * 8192.0;
static double phase2Time = 0;            // the game time the second phase has been taken to
static double phase2Real = 0;            // the game time of the picture (or tick) that took it there
static double phase2Moment = 0;          // the moment the tick's own picture is placed for (mask 8388608: see above Place)
static double phase2AtTicks = 0, phase2InBetween = 0;   // what it was given, for the log
static LONG phase2Ticks = 0;

// Quantize VFX deltas to whole 1/8192 s clock units (mask2 bit 4).
// Each VFX instance stores elapsed time in integer 1/8192 s units and truncates fractional units per update
// (exe+0xaa58f7..0xaa60f4: cvttss2si added to instance+0x18). Passing fractional sub-step deltas loses the
// remainder every frame, making instance lifetimes (such as Aku Aku's periodic point light) drift behind
// second-based timers and overlap. Floor to whole units and leave the fractional remainder in the accumulator.
static double Whole(double units) {
    return (mask2 & 16) ? floor(units + 1e-6) : units;
}


// Full initial step for newly spawned VFX instances (mask2 bit 5).
// VFX instances whose first update (0xaa5680, called at exe+0xaafa96) runs with a tiny high-FPS delta can render
// an initial white-ring flash (e.g., spin start). When an instance has zero elapsed time (+0x18 == 0) and no
// completed loops/paused bit (+0x54 & 0x3fe0000 == 0), temporarily override context+0xcc with a full 136/8192 s
// step—except for effects respawned on every frame (identified by seeing the same effect+0x10 in the prior 2 passes).
typedef UINT32 (*InstanceFn)(BYTE* instance, BYTE* context);
static InstanceFn realInstance = nullptr;
static LONG firstUpdates = 0, everyCall = 0;
static UINT32 effectPass = 0;            // the effects' calls, both phases counted
static BYTE* firstOf[3][48];             // the effects that had a first update in each of the last three calls
static int firstCount[3] = { 0, 0, 0 };
static UINT32 firstPass[3] = { 0, 0, 0 };

static bool FirstBefore(BYTE* effect, UINT32 pass) {
    int slot = (int)(pass % 3);
    if (firstPass[slot] != pass) return false;
    for (int i = 0; i < firstCount[slot]; i++)
        if (firstOf[slot][i] == effect) return true;
    return false;
}

static UINT32 EffectInstanceAs(BYTE* instance, BYTE* context) {
    if ((mask2 & 32) && gated && (mask & 4096)) {
        const float step = 136.0f / 8192.0f;                // (a whole number of units: see Whole)
        float* time = (float*)(context + 0xcc);
        UINT32 flags = *(UINT32*)(instance + 0x54);
        if (*(UINT32*)(instance + 0x18) == 0 && (flags & 0x3fe0000) == 0 && *time > 0.0f && *time < step) {
            BYTE* effect = *(BYTE**)(instance + 0x10);
            bool again = FirstBefore(effect, effectPass - 1) || FirstBefore(effect, effectPass - 2);
            int slot = (int)(effectPass % 3);
            if (firstPass[slot] != effectPass) {
                firstPass[slot] = effectPass;
                firstCount[slot] = 0;
            }
            if (firstCount[slot] < 48) firstOf[slot][firstCount[slot]++] = effect;
            if (again) {
                everyCall++;
            } else {
                float kept = *time;
                *time = step;
                UINT32 result = realInstance(instance, context);
                *time = kept;
                firstUpdates++;
                return result;
            }
        }
    }
    return realInstance(instance, context);
}

// Advances the VFX phase 2 accumulator at a simulation tick (returns seconds).
// When mask2 bit 15 (32768) and bit 5 (32) are both set, phase 2 advances directly to phase2Moment (matching
// phase 1's timestamp) without enforcing kPhase2Floor, since new instances already receive a full first step.
static float Phase2AtTick() {
    bool even = (mask2 & 32768) && (mask2 & 32);
    double to = even && (mask & 4194304) ? phase2Moment : stepTime;
    double left = to - phase2Time;
    if (!(left >= 0.0 && left <= 2.0 * kStep)) left = kStep, phase2Time = to - kStep;     // (out of step: a whole one)
    double floor = even ? 0.0 : kPhase2Floor;
    double given = Whole(left < floor ? floor : left);
    phase2Time += given;
    phase2Real = mask & 8388608 ? phase2Moment : stepTime;
    phase2AtTicks += given;
    phase2Ticks++;
    return (float)(given / 8192.0);
}

// The same for a picture between two ticks: an even share of what the tick left of the step. Seconds.
static float Phase2Share() {
    double to = (double)GameTime(), end = stepTime + kStep, given = 0.0;
    if (to > end) to = end;
    double real = end - phase2Real, own = end - phase2Time;
    if (to > phase2Real && real > 0.0 && real <= 2.0 * kStep && own > 0.0 && own <= 2.0 * kStep) given = (to - phase2Real) * own / real;
    if (given > own) given = own;
    given = Whole(given);
    phase2Time += given;
    phase2InBetween += given;
    if (to > phase2Real) phase2Real = to;
    return (float)(given / 8192.0);
}

// Sync VFX model animation dt subtraction with stage-0 shader clock delta (mask2 bit 8).
// CVfxDrawModelOperator (0x2e5e20) updates a model's animation offset via command 0x405 (0x30fbe0 -> vtable +0x158
// at 0x32ae40): it adds (t - clock->gameDt) * speed to (+0x50 -> +0x14), and 0x32aed0 adds clock->gameDt back for
// the animation job, while draw stage 0 (0x30e5d0 -> 0x2fba10 -> 0xafa5a0) evaluates clock+0x24 * speed + offset
// (driving texture scroll, e.g., the Crash 2 boss-portal haze). On draw-only frames clock->gameDt still holds the
// full 1/60 s tick step while clock+0x24 only advances by the per-frame delta, making the net time run backwards at
// >120 FPS. Patching the two `movss xmm0, [rdi+0x28]` loads at exe+0x32ae7c and exe+0x32b00e to read *modelDtValue
// (the actual stage-0 clock+0x24 delta since the previous rendered frame) restores exact forward progression.
static volatile LONG* modelDtUse = nullptr;              // 1: the two loads read *modelDtValue
static volatile float* modelDtValue = nullptr;
static UINT32 stageNowBefore = 0;                         // the clock's time stage 0 saw in the picture before
static bool stageNowKnown = false;

// A picture's draw stage 0 sees the clock at `now` (its units): what the model calls of that picture take off.
static void ModelDtAt(UINT32 now) {
    if (!modelDtUse) return;
    double moved = (double)(UINT32)(now - stageNowBefore);
    bool use = (mask2 & 256) && stageNowKnown && moved <= 2.0 * kStep;
    if (use) *modelDtValue = (float)(moved / 8192.0);
    *modelDtUse = use ? 1 : 0;
    stageNowBefore = now;
    stageNowKnown = true;
}

static void ReapplyOwnBolts();                              // (see BoltTake)
static bool LendTickCameras();                              // (see there)

static void TickVfxPhase(void* vfx, UINT32 minusOne, bool second) {
    if (second) ReapplyOwnBolts();                          // (the game set its own bolts late in the tick, after the first phase)
    bool lent = second && LendTickCameras();
    BYTE* clock = *(BYTE**)(Exe::AtZ(base, 0x1a61888));
    if (effectsStep >= 0.0f) {
        BYTE* context = vfx ? *(BYTE**)((BYTE*)vfx + 0x10) : nullptr;
        if (!second) memcpy(&minusOne, &effectsStep, 4);
        else if (clock && context && (mask & 1048576)) {
            *(float*)(context + 0xcc) = Phase2AtTick();
        }
    }
    effectPass++;
    shortLived++;
    ((VfxPhaseFn)(Exe::AtZ(base, 0x30e930)))(vfx, minusOne, second);
    shortLived--;
    if (lent) RestoreCameras();                             // (the rest of the tick sees the game's own)
}

// Per-frame GUI timing (mask 32768).
// CGuiManager::update reads clock+0x1c (real dt). On draw-only iterations Submit() supplies the elapsed delta since
// the last GUI update up to the next tick boundary, and the tick's own call (exe+0x16a1ff, redirected to TickGui)
// receives the remaining fraction of the step so cumulative GUI animation speed matches 60 Hz.
typedef void (*UpdateFn)(void* manager);
static bool guiTimed = false;            // the tick's GUI update comes through TickGui
static double guiTime = 0;               // the game time the GUI has been taken to
static float guiStep = -1.0f;            // seconds a tick's own GUI update is to see; below 0: the clock's own

// Screen fades on the 60 Hz steps above 60 FPS. Vehicles (plane, jet ski, land: CVehicleComponent::canUpdate
// exe+0x6f9fd0, gates at 0x6fda9d / 0x556ebd / 0x48dd35) do not move while CGuiManager::isFading (exe+0x142950 -> the fade
// manager at [gui + 0xa8]). At caps <= 60 the level's 1 s fade-in ends on a step boundary. Above 60 the GUI also updates
// on draw-only iterations with fractional time (Submit, mask 32768), so the fade could end a step early or late, varying
// per launch. The fade manager's update (exe+0x16c740, called at 0x16d184 inside CGuiManager::update) is given no time
// and no completion on draw-only iterations and the tick's own step on a tick; the rest of the GUI keeps per-frame time.
// Caps <= 60, the pause and loads have no draw-only iterations and no tick step: those calls pass through unchanged.
typedef void(__fastcall* FadeUpdateFn)(void* fader, float dt, BYTE noComplete);
static FadeUpdateFn realFadeUpdate = nullptr;
static bool inSubmitGui = false;         // Submit's GUI update (a draw-only iteration)
static bool inTickGui = false;           // the tick's GUI update (TickGui)
static float tickFadeDt = -1.0f;         // the tick's step in seconds while a gated tick runs; below 0: none

static void __fastcall StepFadeUpdate(void* fader, float dt, BYTE noComplete) {
    if (inSubmitGui) { realFadeUpdate(fader, 0.0f, 1); return; }
    if (inTickGui && tickFadeDt >= 0.0f) { realFadeUpdate(fader, tickFadeDt, noComplete); return; }
    realFadeUpdate(fader, dt, noComplete);
}

static void TickGui(void* gui) {
    BYTE* clock = *(BYTE**)(Exe::AtZ(base, 0x1a61888));
    bool swap = guiStep >= 0.0f && clock;
    float kept = swap ? *(float*)(clock + 0x1c) : 0.0f;
    if (swap) *(float*)(clock + 0x1c) = guiStep;
    shortLived++;
    inTickGui = true;
    (*(UpdateFn*)(*(BYTE**)gui + Exe::Slot(0xb0)))(gui);
    inTickGui = false;
    shortLived--;
    if (swap) *(float*)(clock + 0x1c) = kept;
}

static void Submit(BYTE* clock) {
    BYTE paused = clock[0x2c];
    float realDt = *(float*)(clock + 0x1c), gameDt = *(float*)(clock + 0x28);
    clock[0x2c] = 1;
    *(float*)(clock + 0x1c) = 0.0f;
    *(float*)(clock + 0x28) = 0.0f;
    void* vfx = *(void**)(Exe::AtZ(base, 0x1a5b010));
    float passed = 0.0f;                                // the time the effects get for this picture
    if (mask & 4096) {
        double to = (double)GameTime();
        if (to > stepTime + kStep) to = stepTime + kStep;
        double ticksPassed = to - effectsTime;
        if (ticksPassed > 0.0 && ticksPassed <= 2.0 * kStep) {
            ticksPassed = Whole(ticksPassed);               // (the rest stays for the next call: see Whole)
            passed = (float)(ticksPassed / 8192.0);
            effectsTime += ticksPassed;
        }
        else if (ticksPassed > 0.0) effectsTime = to;
    }
    UINT32 time = 0xbf800000u;                          // -1.0: the clock's (none: it is shown as paused, with no time passed)
    if (mask & 4096) memcpy(&time, &passed, 4);
    if ((mask & 1) && vfx) {
        *(float*)(clock + 0x28) = passed;
        ((VfxBeginFn)(Exe::AtZ(base, 0x316b50)))(vfx, true);
        effectPass++;
        ((VfxPhaseFn)(Exe::AtZ(base, 0x30e930)))(vfx, time, false);
        *(float*)(clock + 0x28) = 0.0f;
        clock[0x2c] = 1;
    }
    BYTE* gui = *(BYTE**)(Exe::AtZ(base, 0x1a8feb8));
    if ((mask & 2) && gui) {
        if ((mask & 32768) && guiTimed) {
            double to = (double)GameTime();
            if (to > stepTime + kStep) to = stepTime + kStep;
            double ticksPassed = to - guiTime;
            if (ticksPassed > 0.0 && ticksPassed <= 2.0 * kStep) *(float*)(clock + 0x1c) = (float)(ticksPassed / 8192.0);
            if (ticksPassed > 0.0) guiTime = to;
        }
        inSubmitGui = true;                                 // (the fades stand still here: see StepFadeUpdate)
        (*(UpdateFn*)(*(BYTE**)gui + Exe::Slot(0xb0)))(gui);
        inSubmitGui = false;
        *(float*)(clock + 0x1c) = 0.0f;
    }
    if ((mask & 1) && vfx) {
        *(float*)(clock + 0x28) = passed;
        if ((mask & 1048576) && (mask & 4096)) {            // its own clock: an even share of what the tick left of the step
            BYTE* context = *(BYTE**)((BYTE*)vfx + 0x10);
            float seconds = Phase2Share();
            if (context) *(float*)(context + 0xcc) = seconds;
            *(float*)(clock + 0x28) = seconds;
        }
        effectPass++;
        ((VfxPhaseFn)(Exe::AtZ(base, 0x30e930)))(vfx, 0xbf800000u, true);
        *(float*)(clock + 0x28) = 0.0f;
        clock[0x2c] = 1;
    }
    BYTE* visual = *(BYTE**)(Exe::AtZ(base, 0x1a58bb0));
    if ((mask & 4) && visual && visual[0x30] == 0) (*(UpdateFn*)(*(BYTE**)visual + Exe::Slot(0xb0)))(visual);
    clock[0x2c] = paused;
    *(float*)(clock + 0x1c) = realDt;
    *(float*)(clock + 0x28) = gameDt;
}

// ---------------- interpolation timestamp ("where") ----------------
// Each simulation tick produces a state at its 1/60 s boundary (t = 1), with the prior tick at t = 0.
// Every rendered frame computes its fractional position `stepPart` in [0, 1] between tick boundaries.
// With mask bit 2048 (always active here), `where[k] = stepPart` in [0, 1]: every rendered frame
// purely interpolates between the two last computed simulation states (one 1/60 s step behind, no extrapolation).
static UINT32 serial = 0, placedFor = 0; // loop iterations; the one "where" was worked out for
enum { kCamera, kModel, kPose };         // interpolation channels: camera, model transforms, skeletal poses
static float where[3] = { 1.0f, 1.0f, 1.0f };
static float stepPart = 0.0f;            // fraction of the current 1/60 s step elapsed, 0..1
static bool drawingOnly = false;
// Loads above a 60 cap are held at 60 FPS: each load frame there takes one 1/60 s step (the fixed-step load below), so
// PresentPacing (dxgi_proxy.cpp) limits those frames to 60 and the loading screen keeps its real speed. Set by every
// such load frame (its loop serial); ends by itself one frame after the last one.
static volatile LONG loadHoldSerial = -10;
static bool LoadHold60() { return (UINT32)(*(volatile UINT32*)&serial - (UINT32)loadHoldSerial) <= 1u; }

// VFX timed emitters (mask 524288).
// 0xaa5540 calls 0xab1670 once per phase (exe+0xaa562f), unconditionally adding a fixed 1/30 s (0xab173d) to each
// waiting emitter (+0x20) regardless of dt. Skipping this call on draw-only iterations keeps emitter bursts at 60 Hz.
typedef void (*EmittersFn)(void* context, bool second);
static EmittersFn realEmitters = nullptr;

static void Emitters(void* context, bool second) {
    if (drawingOnly && (mask & 524288)) return;
    realEmitters(context, second);
}

// Effect starts on the ticks (mask2 524288).
// An effect asked for during a tick waits in its effects context's queue (+0xa8) for the next effects pass, which
// starts it with 0xaad2a0: once per phase (exe+0xaa5623, right before the timed emitters) and, when an instance asks
// for one while the instances are updated (+0xa2 set), after that instance together with the timed emitters
// (exe+0xaafac5 / exe+0xaafad1; 0xaad2a0 clears +0xa2 at 0xaad538). Starting an effect runs its operators' start
// (vtable +0xf8, called at 0xa2c234 / 0xa2c2d3), and some of them do nothing while the game clock shows paused:
// CVfxDrawDebrisOperator's (0x2dda00) then makes no pieces and says so, and the effect's debris never appears (the
// wooden fences of Boulders and Boulder Dash break into flying planks at 60 but vanished above 60); its sibling at
// 0x2de690 likewise registers nothing. At caps <= 60 every effects pass belongs to a tick. Above 60 the draw-only
// iterations' passes (Submit) show the clock paused, and the first of them took whatever a tick had asked for after
// its own pass. Leaving the queue (and the +0xa2 pair) to the next tick starts each effect in a tick's own pass, at
// the same tick as at 60.
typedef void (*StartsFn)(void* context, BYTE second);
static StartsFn realStarts = nullptr;
static EmittersFn realMidEmitters = nullptr;
static bool startsHooked = false;        // all three sites are ours (else every call passes through)
static LONG startsHeld = 0;              // draw-only passes that left an asked-for effect to the next tick

static bool HoldStarts() {
    return startsHooked && drawingOnly && gated && (mask2 & 524288);
}

static void Starts(void* context, BYTE second) {
    if (HoldStarts()) {
        __try {
            BYTE* queue = *(BYTE**)((BYTE*)context + 0xa8);
            if (queue && *(INT32*)(queue + 0x10) > 0) startsHeld++;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return;
    }
    realStarts(context, second);
}

static void MidEmitters(void* context, bool second) {
    if (HoldStarts()) return;                               // (the start this call follows waits for the tick too)
    realMidEmitters(context, second);
}
static UINT32 tickNumber = 1;
static bool uncappedRan = false;         // gameplay ran on the native path with Uncapped Physics since the last tick

static UINT32 EffectInstance(BYTE* instance, BYTE* context) {
    return EffectInstanceAs(instance, context);
}

// Align tick-frame rendering with tick entry timestamp (masks 4194304..67108864).
// Both tick frames and draw-only frames advance time-driven subsystems (VFX, GUI, shaders, camera, models, bones)
// to the iteration's entry time (`tickEntry`, clamped to [stepTime, stepTime + kStep]) rather than the raw tick
// boundary, keeping visual motion evenly spaced across tick and non-tick frames.
static double tickEntry = 0;             // the game time the last tick's iteration began at
static double tickLag = 0, tickLagSum = 0;   // from there to its Place: the last tick's, and all since the log's last line
static LONG tickLags = 0;

static double TickMoment(UINT32 now) {
    double moment = (double)now;
    if (moment < stepTime) moment = stepTime;
    if (moment > stepTime + kStep) moment = stepTime + kStep;
    return moment;
}

// Ocean wave shader time interpolation (mask2 bit 0).
// CWavePoolComponent::update (exe+0x562410) advances _timeElapsed (+0x40) on ticks and copies it into its
// CWaveParametersBundle ([component+0x30]+0x1c) via 0x58d870 (called at exe+0x562552). Hooking that call records
// active wave pools; WavesAt() adds the elapsed sub-step time into bundle+0x1c for rendering, and RestoreWaves()
// restores the tick value before the next simulation step.
typedef void (*WavePoolFn)(BYTE* component);
struct WavePool { BYTE* component; UINT32 tickNumber; };
static WavePool wavePools[8];
static LONG wavesAtTicks = 0, wavesInBetween = 0;

static void WavePoolBundle(BYTE* component) {
    ((WavePoolFn)(Exe::AtZ(base, 0x58d870)))(component);
    if (!gated || drawingOnly || !component) return;
    WavePool* pool = nullptr;
    for (int i = 0; i < 8 && !pool; i++) if (wavePools[i].component == component) pool = &wavePools[i];
    for (int i = 0; i < 8 && !pool; i++) if (!wavePools[i].component || wavePools[i].tickNumber != tickNumber) pool = &wavePools[i];
    if (!pool) return;
    pool->component = component;
    pool->tickNumber = tickNumber;
}

// The bundles' time for a moment of the game's time; at or before the boundary: the tick's own.
static void WavesAt(double moment) {
    double since = (moment - stepTime) / 8192.0;
    if (!(since > 0.0)) since = 0.0;
    if (since > kStep / 8192.0) since = kStep / 8192.0;
    __try {
        for (int i = 0; i < 8; i++) {
            BYTE* component = wavePools[i].component;
            if (!component || wavePools[i].tickNumber != tickNumber) continue;
            BYTE* bundle = *(BYTE**)(component + 0x30);
            if (!bundle) continue;
            *(float*)(bundle + 0x1c) = *(float*)(component + 0x40) + (float)since;
            if (since > 0.0) { if (drawingOnly) wavesInBetween++; else wavesAtTicks++; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void RestoreWaves() {
    WavesAt(stepTime);
}

// Box-light UV animation sheet timing (mask2 bit 13).
// CBoxLight::update (exe+0x1ac360) runs on every rendered frame from the light-list fill (0x321610, 0x3276b0) and
// advances _uvAnimation (+0xb8, igVfxAnimatedFrame; position +0xc4, rng +0xcc) via 0xaae950 (called at exe+0x1ac409)
// using clock+0x28. Because clock+0x28 retains the tick's 1/60 s step on draw-only frames, caustic sheets would run
// proportionally faster than 60 Hz. BoxSheetAdvance feeds per-frame elapsed time (captured once per iteration) and
// notifies CausticSheet::OnLight for the high-framerate caustic replacement sheet.
typedef void (*FrameAdvanceFn)(BYTE* animation, float dt, BYTE* instance, float zero, UINT32* rng);
static SRWLOCK boxSheetLock = SRWLOCK_INIT;
static double boxSheetTime = 0.0;        // the game time the box lights' sheets have been taken to (8192 a second)
static double boxSheetTickTo = 0.0;      // a tick's own picture: the time its sheets are taken to (set with the effects')
static UINT32 boxSheetIteration = 0, boxSheetTaken = 0xffffffffu;   // (this iteration; the one the time was taken for)
static float boxSheetDt = 0.0f;          // the time this iteration's sheets get, in seconds
static volatile LONG boxSheetCalls = 0, boxSheetPictures = 0;
static double boxSheetGiven = 0.0;       // seconds given in all (the log: it should match the time that passed)
static float boxSheetGameDt = 0.0f;      // (the log: the clock's game dt the last call came with)

static void BoxSheetAdvance(BYTE* animation, float dt, BYTE* instance, float zero, UINT32* rng) {
    CausticSheet::OnLight(animation, instance);             // high-framerate caustic sheet hook (caustic_sheet.h)
    if (gated && (mask2 & 8192)) {
        boxSheetGameDt = dt;
        AcquireSRWLockExclusive(&boxSheetLock);
        if (boxSheetTaken != boxSheetIteration) {           // the first sheet of this picture: its time taken
            boxSheetTaken = boxSheetIteration;
            double to = drawingOnly ? (double)GameTime() : boxSheetTickTo;
            if (to > stepTime + kStep) to = stepTime + kStep;
            double passed = to - boxSheetTime;
            boxSheetDt = passed > 0.0 && passed <= 2.0 * kStep ? (float)(passed / 8192.0) : 0.0f;
            if (passed > 0.0) boxSheetTime = to;
            boxSheetGiven += boxSheetDt;
            boxSheetPictures++;
        }
        dt = boxSheetDt;
        ReleaseSRWLockExclusive(&boxSheetLock);
        InterlockedIncrement(&boxSheetCalls);
    }
    ((FrameAdvanceFn)(Exe::AtZ(base, 0xaae950)))(animation, dt, instance, zero, rng);
}

// Gate water/mud ripple render passes to simulation ticks only (mask2 bit 14).
// The waterSimulationBundle pass chain (waterSimulation, newWaterRipples, blurWaterSimulation, and
// waterSimulationGenerateNormals) includes a dt-independent blur pass and must run once per 60 Hz tick.
// Each pass populates its command-list gate ([pass+0x168]+0x161, checked by the executor at 0xb95797) inside vtable
// slot +0xc8 (igSceneRenderPass 0xafcc90, igFullScreenRenderPass 0xafc7e0). Wrapping both vtable slots clears
// +0x161 for those passes on draw-only frames so the ripple simulation runs at 60 Hz while rendering reuses its output.
typedef void (*PassListFn)(BYTE* pass, void* context);
static PassListFn realScenePassList = nullptr, realFullScreenPassList = nullptr;
static LONG waterGatesShut = 0, waterGatesOpen = 0;

static bool WaterPass(BYTE* pass) {
    char name[40] = { 0 };
    __try {
        const char* s = *(const char**)(pass + 0x10);
        for (int i = 0; s && i < 39 && s[i] >= 32 && s[i] < 127; i++) name[i] = s[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return strncmp(name, "waterSimulation", 15) == 0 || strncmp(name, "blurWaterSimulation", 19) == 0 ||
           strncmp(name, "newWaterRipples", 15) == 0;
}

static void WaterGate(BYTE* pass) {
    if (!gated || !(mask2 & 16384) || !pass || !WaterPass(pass)) return;
    __try {
        BYTE* state = *(BYTE**)(pass + 0x168);
        if (!state) return;
        if (drawingOnly) { state[0x161] = 0; InterlockedIncrement(&waterGatesShut); }
        else if (state[0x161]) InterlockedIncrement(&waterGatesOpen);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}


static void ScenePassList(BYTE* pass, void* context) {
    realScenePassList(pass, context);
    WaterGate(pass);
}

static void FullScreenPassList(BYTE* pass, void* context) {
    realFullScreenPassList(pass, context);
    WaterGate(pass);
}

// Re-queue active Bink movies on draw-only frames (mask2 bit 6).
// CMovieManager::update (exe+0x325c40, called at 0x169da2) appends playing movies to manager+0x38 via 0xdd3ac0;
// draw stage 0 (0x30e5d0 at 0x30e6ba) calls 0x2e5000 to emit movie+0xc0 draw calls and empties the list. Without
// re-queuing, draw-only frames see an empty list and flash the scene behind the video. KeepMovies() snapshots the
// list in TickStage0 before stage 0 drains it, and MoviesAgain() re-inserts entries under manager+0x28's lock
// (vtable +0xe8 lock, +0xd8 unlock, matching 0xe18820/0xe19400) before draw-only stage 0. Bink decoding advances
// on ticks via exe+0xab4300.
typedef void (*ListAddFn)(void* list, void* item);
typedef void (*LockFn)(void* lock, bool wait);
typedef void (*UnlockFn)(void* lock);

static const UINT32 moviesAt = 0x1a6b9a8, listAddAt = 0xdd3ac0;   // CMovieManager and the list's "add" (see MoviesAgain)
static void* moviesKept[8] = { nullptr };
static int movieCount = 0;
static LONG moviesAgain = 0;

static void KeepMovies() {
    movieCount = 0;
    if (!moviesAt) return;
    __try {
        BYTE* movies = *(BYTE**)(Exe::AtZ(base, moviesAt));
        BYTE* list = movies ? *(BYTE**)(movies + 0x38) : nullptr;
        if (!list) return;
        INT32 count = *(INT32*)(list + 0x10);
        void** items = *(void***)(list + 0x20);
        for (INT32 i = 0; i < count && i < 8 && items; i++)
            if (items[i]) moviesKept[movieCount++] = items[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        movieCount = 0;
    }
}

static void MoviesAgain() {
    if (!(mask2 & 64) || movieCount == 0 || !moviesAt || !listAddAt) return;
    void* lock = nullptr;
    __try {
        BYTE* movies = *(BYTE**)(Exe::AtZ(base, moviesAt));
        BYTE* list = movies ? *(BYTE**)(movies + 0x38) : nullptr;
        void* wanted = movies ? *(void**)(movies + 0x28) : nullptr;
        if (!list || !wanted) return;
        (*(LockFn*)(*(BYTE**)wanted + Exe::Slot(0xe8)))(wanted, true);
        lock = wanted;
        if (*(INT32*)(list + 0x10) == 0) {
            for (int i = 0; i < movieCount; i++) ((ListAddFn)(Exe::AtZ(base, listAddAt)))(list, moviesKept[i]);
            moviesAgain++;
        }
        lock = nullptr;
        (*(UnlockFn*)(*(BYTE**)wanted + Exe::Slot(0xd8)))(wanted);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        movieCount = 0;
        if (lock) (*(UnlockFn*)(*(BYTE**)lock + Exe::Slot(0xd8)))(lock);
    }
}

// The shaders' time of a tick's own picture (mask 67108864, with 65536): the tick's draw stage
// 0 (exe+0x16a3ca, made a call of this) sees the clock's game time (clock+0x24) moved on by
// what had passed of the step when the tick's iteration began, as a draw-only picture's
// does (see above Draw); the simulation, before it in the frame, has seen the boundary's.
static void TickStage0(void* render, bool one) {
    BYTE* clock = *(BYTE**)(Exe::AtZ(base, 0x1a61888));
    UINT32 kept = clock ? *(UINT32*)(clock + 0x24) : 0;
    double since = tickEntry - stepTime;
    bool moved = gated && clock && (mask & 65536) && (mask & 67108864) && since > 0.0 && since <= kStep;
    if (gated && (mask2 & 1)) WavesAt(tickEntry);
    if (moved) *(UINT32*)(clock + 0x24) = kept + (UINT32)since;
    if (gated && clock) ModelDtAt(*(UINT32*)(clock + 0x24));   // (a tick's own picture: see ModelDtAt)
    KeepMovies();                                           // (every frame of the game's own, on ticks or not)
    ((FirstStageFn)(Exe::AtZ(base, 0x30e5d0)))(render, one);
    if (moved) *(UINT32*)(clock + 0x24) = kept;
}

static void Place(bool forDraw = true) {                         // (forDraw false: LendTickCameras, before the draw)
    double time = (double)GameTime();
    if (!drawingOnly && time >= tickEntry && time - tickEntry <= kStep) {
        if (forDraw) {
            tickLag = time - tickEntry;
            tickLagSum += tickLag;
            tickLags++;
        }
        if (mask & 33554432) time = tickEntry;
    }
    double part = (time - stepTime) / kStep;
    if (part < 0.0) part = 0.0;
    stepPart = (float)(part > 1.0 ? 1.0 : part);
    for (int i = 0; i < 3; i++) where[i] = stepPart;
    if (forDraw) placedFor = serial;
}

static void Quaternion(const float* m, float* q) {              // m: 3 x 3, rows; q: w x y z
    float trace = m[0] + m[4] + m[8];
    if (trace > 0.0f) {
        float s = sqrtf(trace + 1.0f) * 2.0f;
        q[0] = s * 0.25f; q[1] = (m[7] - m[5]) / s; q[2] = (m[2] - m[6]) / s; q[3] = (m[3] - m[1]) / s;
    } else if (m[0] > m[4] && m[0] > m[8]) {
        float s = sqrtf(1.0f + m[0] - m[4] - m[8]) * 2.0f;
        q[0] = (m[7] - m[5]) / s; q[1] = s * 0.25f; q[2] = (m[1] + m[3]) / s; q[3] = (m[2] + m[6]) / s;
    } else if (m[4] > m[8]) {
        float s = sqrtf(1.0f + m[4] - m[0] - m[8]) * 2.0f;
        q[0] = (m[2] - m[6]) / s; q[1] = (m[1] + m[3]) / s; q[2] = s * 0.25f; q[3] = (m[5] + m[7]) / s;
    } else {
        float s = sqrtf(1.0f + m[8] - m[0] - m[4]) * 2.0f;
        q[0] = (m[3] - m[1]) / s; q[1] = (m[2] + m[6]) / s; q[2] = (m[5] + m[7]) / s; q[3] = s * 0.25f;
    }
}


// Blends two affine transform matrices: SLERP on the rotation part (for rotations <= 120 deg with positive
// determinant) and linear interpolation on scale and translation; falls back to element-wise lerp for mirrors or
// degenerate axes.
// For skinning blend matrices (skinning == true, t in [0, 1]), uses direct element-wise linear interpolation:
// a skinning matrix embeds the inverse bind pose in its translation column, so decomposing and SLERPing rotation
// separately from translation introduces an arc error proportional to distance from the model origin * (1 - cos(A/2)),
// distorting facial features and joints far from the origin. Element-wise lerp places every skinned vertex along
// the straight segment between the two tick poses.
static bool skinning = false;            // true while blending skinning matrices (WritePose)

static void BlendAffine(const float* a, const float* b, float t, float* out) {
    if (memcmp(a, b, 64) == 0) {
        memcpy(out, b, 64);
        return;
    }
    if (skinning && t >= 0.0f && t <= 1.0f) {                   // element-wise lerp for skinning matrices (see above)
        for (int e = 0; e < 16; e++) out[e] = a[e] + (b[e] - a[e]) * t;
        return;
    }
    bool rows = b[3] == 0.0f && b[7] == 0.0f && b[11] == 0.0f;   // the position is the last row, the axes are the rows
    float ra[9], rb[9], sa[3], sb[3];
    bool plain = false;
    for (int i = 0; i < 3; i++) {
        float la = 0.0f, lb = 0.0f;
        for (int j = 0; j < 3; j++) {
            float va = rows ? a[i * 4 + j] : a[j * 4 + i], vb = rows ? b[i * 4 + j] : b[j * 4 + i];
            ra[i * 3 + j] = va; rb[i * 3 + j] = vb;
            la += va * va; lb += vb * vb;
        }
        sa[i] = sqrtf(la); sb[i] = sqrtf(lb);
        if (sa[i] < 1e-6f || sb[i] < 1e-6f) { plain = true; break; }
        for (int j = 0; j < 3; j++) { ra[i * 3 + j] /= sa[i]; rb[i * 3 + j] /= sb[i]; }
    }
    if (!plain) {
        float da = ra[0] * (ra[4] * ra[8] - ra[5] * ra[7]) - ra[1] * (ra[3] * ra[8] - ra[5] * ra[6]) + ra[2] * (ra[3] * ra[7] - ra[4] * ra[6]);
        float db = rb[0] * (rb[4] * rb[8] - rb[5] * rb[7]) - rb[1] * (rb[3] * rb[8] - rb[5] * rb[6]) + rb[2] * (rb[3] * rb[7] - rb[4] * rb[6]);
        plain = da < 0.5f || db < 0.5f;
    }
    if (plain) {
        float u = t > 1.0f ? 1.0f : t;
        for (int e = 0; e < 16; e++) out[e] = a[e] + (b[e] - a[e]) * u;
        return;
    }
    float qa[4], qb[4], q[4];
    Quaternion(ra, qa);
    Quaternion(rb, qb);
    float d = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
    if (d < 0.0f) {
        d = -d;
        for (int k = 0; k < 4; k++) qb[k] = -qb[k];
    }
    if (d > 0.999999f) {
        for (int k = 0; k < 4; k++) q[k] = qa[k] + (qb[k] - qa[k]) * t;
    } else if (d < 0.5f) {                                       // more than 120 degrees: no arc to follow
        for (int k = 0; k < 4; k++) q[k] = t < 0.5f ? qa[k] : qb[k];
    } else {
        float angle = acosf(d), s = sinf(angle);
        float wa = sinf((1.0f - t) * angle) / s, wb = sinf(t * angle) / s;
        for (int k = 0; k < 4; k++) q[k] = wa * qa[k] + wb * qb[k];
    }
    float n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n < 1e-6f) {
        memcpy(out, b, 64);
        return;
    }
    float w = q[0] / n, x = q[1] / n, y = q[2] / n, z = q[3] / n;
    float r[9] = { 1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w), 2.0f * (x * z + y * w),
                   2.0f * (x * y + z * w), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w),
                   2.0f * (x * z - y * w), 2.0f * (y * z + x * w), 1.0f - 2.0f * (x * x + y * y) };
    memcpy(out, b, 64);
    for (int i = 0; i < 3; i++) {
        float scale = sa[i] + (sb[i] - sa[i]) * t;
        for (int j = 0; j < 3; j++) out[rows ? i * 4 + j : j * 4 + i] = r[i * 3 + j] * scale;
        int at = rows ? 12 + i : 3 + i * 4;
        out[at] = a[at] + (b[at] - a[at]) * t;
    }
}

// ---------------- camera interpolation (mask 64) and shake separation (mask 2147483648) ----------------
// CCameraSystem ([exe+0x1a890e0]) stores camera instances in its list (+0x20: count at +0x10, array at +0x20),
// each holding four 4x4 matrices at +0x180 (view), +0x1c0 (projection), +0x200 (view*proj), +0x240 (inverse).
// KeepCameras snapshots these 256 bytes each tick, BlendCameras writes interpolated matrices for rendering (kept
// intact past the draw stages since rendering reads them asynchronously), and RestoreCameras restores the tick's
// unblended matrices before the next simulation step.
//
// Camera shake (mask 2147483648):
// The camera update (exe+0x3775e0) builds the view from its camera model (+0x80 position, +0x8c Euler angles) after
// calling the shake system (+0x20) via exe+0x377230 at exe+0x377825 (which adds pitch/yaw offsets via 0x377090).
// Hooking 0x377825 captures the pitch/yaw delta; ShakeApart rebuilds the unshaken view using the engine's own
// math routines (0xdc6980 rotation, 0xdc8740 vector rotate with constants 0x1a0c4d0/0x1a0c4e0, 0xdc2cd0 look-at,
// 0xdc3df0 mul, 0xdc1d10 inverse), verifies it reproduces the game's view before subtracting shake, and factors
// out the shake transform so LayShake can interpolate and apply it cleanly over the blended view.
struct Camera {
    BYTE* instance; bool both; float before[64], tick[64];
    float real[64];                     // the tick's own as the game made them (tick: without the shake, if shaken)
    bool shaken, shakenBefore;          // this tick's update shook it; the tick before's did
    float shake[16], shakeBefore[16];   // the view without the shake, times this, is the game's view
};
static Camera cameras[8];
static int cameraCount = 0;
static UINT32 camerasOf = 0;             // the tick they were kept in
static LONG blended = 0, cutsByTurn = 0;

// Where a camera is, from its view matrix (the point the view takes to nothing): minus the position part turned
// back by the rotation part. The position part is the last row (m[12..14], the axes in the columns of the rows
// above) or the last column (m[3], m[7], m[11]), as BlendAffine tells them apart.
static void CameraPlace(const float* m, float* place) {
    bool rows = m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f;
    for (int j = 0; j < 3; j++) {
        float sum = 0.0f;
        for (int i = 0; i < 3; i++) sum += rows ? m[12 + i] * m[j * 4 + i] : m[i * 4 + j] * m[i * 4 + 3];
        place[j] = -sum;
    }
}

typedef void (*ShakeFn)(void* shake, float dt, float* model);
typedef void (*RotationFn)(float* out, float x, float y, float z);
typedef void (*TurnVectorFn)(const float* rotation, const float* vector, float* out);
typedef void (*LookFn)(float* view, const float* position, const float* forward, const float* up);
typedef void (*TimesFn)(float* out, const float* a, const float* b);
typedef int (*InverseFn)(float* out, const float* in);
struct Shake { BYTE* instance; UINT32 tickNumber; float pitch, yaw, fromPitch, fromYaw; };  // what a tick's update turned that camera by (from: Xbox only)
static Shake shakes[8];
static LONG shakesApart = 0, shakesNotAsRead = 0;

static float HalfTurn(float angle) {                            // into -pi..pi
    if (!(fabsf(angle) < 100.0f)) return 0.0f;
    while (angle > 3.14159265f) angle -= 6.28318531f;
    while (angle < -3.14159265f) angle += 6.28318531f;
    return angle;
}

static void CameraShake(void* shake, float dt, float* model) {
    float pitch = model[4], yaw = model[5];
    ((ShakeFn)(Exe::AtZ(base, 0x377230)))(shake, dt, model);
    if (!gated || !(mask & 2147483648u)) return;
    BYTE* instance = (BYTE*)model - 0x80;
    Shake* s = nullptr;
    for (int i = 0; i < 8 && !s; i++) if (shakes[i].instance == instance) s = &shakes[i];
    for (int i = 0; i < 8 && !s; i++) if (!shakes[i].instance || tickNumber - shakes[i].tickNumber > 600) s = &shakes[i];
    if (!s) return;
    s->instance = instance;
    s->tickNumber = tickNumber;
    s->pitch = HalfTurn(model[4] - pitch);
    s->yaw = HalfTurn(model[5] - yaw);
}

// Xbox build: 0x377230 is inlined into the camera's update 0x361aa0 (its loop 0x361eb0..0x361fe5: the shakes' step
// 0x361460 = Steam 0x377090 is the only thing in it that turns the model, called at 0x361ee5 once per shake). The
// tick's first step notes the model's angles before it; every step then sets what the tick turned the camera by from
// those, so the last one leaves exactly the Steam hook's after - before over the whole loop (not a sum of steps).
typedef BYTE (*XboxShakeItemFn)(void* item, void* shake, float dt, float* model);
static BYTE XboxCameraShake(void* item, void* shake, float dt, float* model) {
    float pitch = model[4], yaw = model[5];
    BYTE done = ((XboxShakeItemFn)(Exe::AtZ(base, 0x377090)))(item, shake, dt, model);
    if (!gated || !(mask & 2147483648u)) return done;
    BYTE* instance = (BYTE*)model - 0x80;
    Shake* s = nullptr;
    for (int i = 0; i < 8 && !s; i++) if (shakes[i].instance == instance) s = &shakes[i];
    for (int i = 0; i < 8 && !s; i++) if (!shakes[i].instance || tickNumber - shakes[i].tickNumber > 600) s = &shakes[i];
    if (!s) return done;
    if (s->instance != instance || s->tickNumber != tickNumber) {
        s->instance = instance;
        s->tickNumber = tickNumber;
        s->fromPitch = pitch;
        s->fromYaw = yaw;
    }
    s->pitch = HalfTurn(model[4] - s->fromPitch);
    s->yaw = HalfTurn(model[5] - s->fromYaw);
    return done;
}

// The tick's own matrices are in c.real. Fills c.tick with what they would be without the
// shake and c.shake with the shake alone; false, and nothing changed: not as read.
static bool ShakeApart(Camera& c, float pitch, float yaw) {
    __try {
        alignas(16) float rotation[4], up[4] = { 0 }, forward[4] = { 0 }, position[4] = { 0 };
        alignas(16) float game[16], without[16], projection[16], both[16], inverse[16], back[16], shake[16];
        const float* model = (const float*)(c.instance + 0x80);
        memcpy(position, model, 12);
        memcpy(game, c.real, 64);
        memcpy(projection, c.real + 16, 64);
        for (int pass = 0; pass < 2; pass++) {              // as the model stands: to be the game's own view; then without the shake
            memcpy(without, game, 64);
            ((RotationFn)(Exe::AtZ(base, 0xdc6980)))(rotation, model[3], model[4] - (pass ? pitch : 0.0f), model[5] - (pass ? yaw : 0.0f));
            ((TurnVectorFn)(Exe::AtZ(base, 0xdc8740)))(rotation, (const float*)(Exe::AtZ(base, 0x1a0c4d0)), up);
            ((TurnVectorFn)(Exe::AtZ(base, 0xdc8740)))(rotation, (const float*)(Exe::AtZ(base, 0x1a0c4e0)), forward);
            ((LookFn)(Exe::AtZ(base, 0xdc2cd0)))(without, position, forward, up);
            if (pass == 0)
                for (int e = 0; e < 16; e++)
                    if (!(fabsf(without[e] - game[e]) <= 0.001f + 0.00001f * fabsf(game[e]))) return false;
        }
        ((TimesFn)(Exe::AtZ(base, 0xdc3df0)))(both, without, projection);
        if (((InverseFn)(Exe::AtZ(base, 0xdc1d10)))(inverse, both)) return false;
        if (((InverseFn)(Exe::AtZ(base, 0xdc1d10)))(back, without)) return false;
        ((TimesFn)(Exe::AtZ(base, 0xdc3df0)))(shake, back, game);
        for (int e = 0; e < 16; e++)                        // a small turn about the camera's own place, or it is not the shake
            if (!(fabsf(shake[e] - (e % 5 == 0 ? 1.0f : 0.0f)) <= (e >= 12 ? 1.0f : 0.25f))) return false;
        memcpy(c.tick, without, 64);
        memcpy(c.tick + 32, both, 64);
        memcpy(c.tick + 48, inverse, 64);
        memcpy(c.shake, shake, 64);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The shake over a picture's blended matrices (m: view, projection, both, inverse).
static void LayShake(const Camera& c, float* m) {
    static const float none[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
    __try {
        alignas(16) float shake[16], view[16], projection[16], shaken[16], both[16], inverse[16];
        const float* from = c.shakenBefore ? c.shakeBefore : none;
        const float* to = c.shaken ? c.shake : none;
        for (int e = 0; e < 16; e++) shake[e] = from[e] + (to[e] - from[e]) * stepPart;
        memcpy(view, m, 64);
        memcpy(projection, m + 16, 64);
        ((TimesFn)(Exe::AtZ(base, 0xdc3df0)))(shaken, view, shake);
        ((TimesFn)(Exe::AtZ(base, 0xdc3df0)))(both, shaken, projection);
        if (((InverseFn)(Exe::AtZ(base, 0xdc1d10)))(inverse, both)) return;
        memcpy(m, shaken, 64);
        memcpy(m + 32, both, 64);
        memcpy(m + 48, inverse, 64);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void KeepCameras() {
    Camera old[8];
    int oldCount = cameraCount;
    memcpy(old, cameras, sizeof(old));
    cameraCount = 0;
    camerasOf = tickNumber;
    if (!(mask & 64)) return;
    __try {
        BYTE* system = *(BYTE**)(Exe::AtZ(base, 0x1a890e0));
        BYTE* list = system ? *(BYTE**)(system + 0x20) : nullptr;
        if (!list) return;
        int count = *(INT32*)(list + 0x10);
        BYTE** items = *(BYTE***)(list + 0x20);
        for (int i = 0; i < count && cameraCount < 8 && items; i++) {
            if (!items[i]) continue;
            Camera& c = cameras[cameraCount++];
            c.instance = items[i];
            c.both = false;
            memcpy(c.tick, items[i] + 0x180, sizeof(c.tick));
            memcpy(c.real, c.tick, sizeof(c.real));
            c.shaken = c.shakenBefore = false;
            if (mask & 2147483648u)
                for (int k = 0; k < 8; k++)
                    if (shakes[k].instance == items[i] && shakes[k].tickNumber == tickNumber && (shakes[k].pitch != 0.0f || shakes[k].yaw != 0.0f)) {
                        c.shaken = ShakeApart(c, shakes[k].pitch, shakes[k].yaw);
                        if (c.shaken) shakesApart++; else shakesNotAsRead++;
                    }
            for (int k = 0; k < oldCount; k++) {
                if (old[k].instance != items[i]) continue;
                memcpy(c.before, old[k].tick, sizeof(c.before));
                c.shakenBefore = old[k].shaken;
                if (c.shakenBefore) memcpy(c.shakeBefore, old[k].shake, sizeof(c.shakeBefore));
                c.both = true;
                // Cut detection: check view rotation delta and world-space camera position delta (CameraPlace).
                // Checking the raw view translation row/column instead would falsely trigger cuts on small
                // rotations far from the world origin because view translation rotates with the camera axes.
                bool turned = false, moved = false, was = false;
                for (int e = 0; e < 16; e++) {
                    float change = fabsf(c.tick[e] - c.before[e]);
                    if ((e & 3) == 3 || e >= 12) was = was || change > 400.0f;
                    else turned = turned || change > 0.25f;
                }
                float now[3], before[3];
                CameraPlace(c.tick, now);
                CameraPlace(c.before, before);
                for (int k = 0; k < 3; k++) moved = moved || !(fabsf(now[k] - before[k]) <= 400.0f);
                if (turned || moved) c.both = false;
                else if (was) cutsByTurn++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cameraCount = 0;
    }
}

// World-space camera interpolation (mask2 bit 31).
// Camera-anchored VFX tracks (eRF_Camera, placed via 0xa96960 from context+0x390+slot*0x250, populated by 0xaabc90
// using 0xdc5b60/0xdc1dd0) derive camera position by inverting the view matrix's rotation part against its translation.
// Element-wise blending of the view matrix introduces a small non-orthogonality error that amplifies by distance from
// the world origin, offsetting camera-relative effects (e.g., collected Wumpa HUD glow). Converting the view to a
// camera world matrix (ViewWorld), blending rotation via SLERP and position linearly (BlendAffine), converting back,
// and recomputing view*proj and inverse via 0xdc3df0/0xdc1d10 keeps camera-relative VFX aligned.
static LONG cameraArcs = 0, cameraArcsLeft = 0;

static bool ViewWorld(const float* v, float* w) {   // a view to the camera's own matrix and back (a rotation's inverse: its transpose)
    if (v[3] != 0.0f || v[7] != 0.0f || v[11] != 0.0f || v[15] != 1.0f) return false;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) w[i * 4 + j] = v[j * 4 + i];
        w[i * 4 + 3] = 0.0f;
    }
    for (int j = 0; j < 3; j++) {
        float sum = 0.0f;
        for (int i = 0; i < 3; i++) sum += v[12 + i] * v[j * 4 + i];
        w[12 + j] = -sum;
    }
    w[15] = 1.0f;
    return true;
}

static bool BlendCamera(const Camera& c, float* m) {
    __try {
        alignas(16) float wb[16], wt[16], w[16], out[64];
        if (!ViewWorld(c.before, wb) || !ViewWorld(c.tick, wt)) { cameraArcsLeft++; return false; }
        bool keep = skinning;
        skinning = false;
        BlendAffine(wb, wt, where[kCamera], w);
        skinning = keep;
        if (!ViewWorld(w, out)) { cameraArcsLeft++; return false; }
        for (int e = 16; e < 32; e++)
            out[e] = c.before[e] + (c.tick[e] - c.before[e]) * where[kCamera];
        ((TimesFn)(Exe::AtZ(base, 0xdc3df0)))(out + 32, out, out + 16);
        if (((InverseFn)(Exe::AtZ(base, 0xdc1d10)))(out + 48, out + 32)) { cameraArcsLeft++; return false; }
        memcpy(m, out, sizeof(out));
        cameraArcs++;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cameraArcsLeft++;
        return false;
    }
}

static void BlendCameras() {
    for (int i = 0; i < cameraCount; i++) {
        Camera& c = cameras[i];
        float* m = (float*)(c.instance + 0x180);
        if (!c.both) continue;
        if ((mask2 & 2147483648u) && BlendCamera(c, m)) {
            if (c.shaken || c.shakenBefore) LayShake(c, m);
            blended++;
            continue;
        }
        for (int e = 0; e < 64; e++)
            m[e] = c.before[e] + (c.tick[e] - c.before[e]) * where[kCamera];
        if (c.shaken || c.shakenBefore) LayShake(c, m);
        blended++;
    }
}

// Per-frame visual-data interpolation (mask2 bit 12).
// CVisualDataManager ([exe+0x1a58bb0]) blends area fog, color grading, and exposure parameters into the active
// block at [[manager+0x10]+0x9a0] (active fields in +0x80..+0x474; light rig reads +0x418/+0x41c at draw time).
// Because Submit() updates it with dt=0 between ticks, visual transitions would step at 60 Hz. KeepVisual snapshots
// the block each tick, BlendVisual linearly interpolates changed float-like words for each rendered frame, and
// RestoreVisual restores the tick snapshot before any update or next tick.
static const int kVisualBytes = 0x500;  // (the changing words seen lie in +0x80 .. +0x474; further on is not known to be the block)
static BYTE* visualBlock = nullptr;
static UINT32 visualOf = 0;
static bool visualBoth = false, visualWritten = false;
static BYTE visualTick[kVisualBytes], visualBefore[kVisualBytes];
static LONG visualBlends = 0, visualWords = 0;

static BYTE* VisualBlock() {
    BYTE* m = *(BYTE**)(Exe::AtZ(base, 0x1a58bb0));
    BYTE* a = m ? *(BYTE**)(m + 0x10) : nullptr;
    return a ? *(BYTE**)(a + 0x9a0) : nullptr;
}

static bool FloatLike(UINT32 w) {                           // (a normal float or zero: not an integer, a flag, a NaN)
    UINT32 e = (w >> 23) & 0xff;
    return e != 0xff && (e != 0 || (w & 0x7fffffff) == 0);
}

static void KeepVisual() {                                  // a tick's own draw: the game's frame has updated it
    if (!(mask2 & 4096)) { visualBlock = nullptr; return; }
    __try {
        BYTE* b = VisualBlock();
        if (!b) { visualBlock = nullptr; return; }
        bool both = b == visualBlock && visualOf + 1 == tickNumber;
        if (both) memcpy(visualBefore, visualTick, kVisualBytes);
        memcpy(visualTick, b, kVisualBytes);
        visualBlock = b;
        visualOf = tickNumber;
        visualBoth = both;
        visualWritten = false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        visualBlock = nullptr;
    }
}

static void RestoreVisual() {
    if (!visualBlock || !visualWritten) return;
    __try { memcpy(visualBlock, visualTick, kVisualBytes); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    visualWritten = false;
}

static void BlendVisual() {
    if (!(mask2 & 4096) || !visualBlock || !visualBoth || visualOf != tickNumber) return;
    __try {
        if (VisualBlock() != visualBlock) return;
        const UINT32* t = (const UINT32*)visualTick;
        const UINT32* b = (const UINT32*)visualBefore;
        float* out = (float*)visualBlock;
        float w = where[kCamera];
        int n = 0;
        for (int i = 0; i < kVisualBytes / 4; i++) {
            if (t[i] == b[i] || !FloatLike(t[i]) || !FloatLike(b[i])) continue;
            float from = *(const float*)&b[i], to = *(const float*)&t[i];
            if (fabsf(to - from) > 1.0e6f) continue;
            out[i] = from + (to - from) * w;
            n++;
        }
        if (n) {
            visualWritten = true;
            visualBlends++;
            visualWords += n;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}


// Before a tick: the tick's own matrices again.
static void RestoreCameras() {
    for (int i = 0; i < cameraCount; i++)
        memcpy(cameras[i].instance + 0x180, cameras[i].real, sizeof(cameras[i].real));
}

// Lend the tick frame's interpolated camera to VFX phase 2 (mask2 bit 18).
// Late-update VFX billboards (e.g., Crash 2 warp-room portal text vfx/UI/Crash2_HUB_Text and collected Wumpa
// flights) orient/position against the camera during phase 2. On draw-only frames Draw() calls BlendCameras() before
// Submit(), whereas on a tick frame phase 2 normally runs against the unblended tick camera before EntityModel blends
// it. LendTickCameras snapshots and writes the blended camera right before phase 2 and restores the real tick camera
// immediately after; CheckLentCameras refreshes the snapshot if anything moves the camera later in the tick.
static LONG camerasLent = 0, lentSame = 0, lentMoved = 0, movedBetweenPhases = 0;
static bool LendTickCameras() {
    if (!gated || drawingOnly || !(mask2 & 262144) || !(mask & 64)) return false;
    __try {
        if (camerasOf != tickNumber && cameraCount && memcmp(cameras[0].instance + 0x180, cameras[0].real, sizeof(cameras[0].real)) != 0)
            movedBetweenPhases++;                           // (the game's camera system ran after the first phase)
        if (camerasOf != tickNumber) KeepCameras();
        if (!cameraCount) return false;
        Place(false);
        BlendCameras();
        camerasLent++;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// A tick's own draw after its cameras were kept at the effects' second phase: what the game has in them should still
// be what was kept. Where it is not (the camera moved later in the tick), the newer is kept as the tick's own.
static void CheckLentCameras() {
    for (int i = 0; i < cameraCount; i++) {
        Camera& c = cameras[i];
        if (memcmp(c.instance + 0x180, c.real, sizeof(c.real)) == 0) { lentSame++; continue; }
        lentMoved++;
        memcpy(c.real, c.instance + 0x180, sizeof(c.real));
        memcpy(c.tick, c.real, sizeof(c.tick));
        c.shaken = false;
    }
}

// Entity-owned model transform (mask 512) and bone (mask 1024) interpolation.
// Draw stage 0 (0x30e5d0 -> 0x207310 -> 0x4c6d90, single call site at exe+0x2073ba) copies each entity's
// transform to its model via 0x17a420([entity+0xb0], matrix), storing it at [[entity+0xb0]+0x28]+0x30.
// Skinned model instances also hold model-space blend (+0xa0, count +0xa8) and bone (+0xb0, count +0xb8) matrix
// arrays updated during simulation. EntityModel snapshots transforms/poses per tick, interpolates them via
// BlendAffine / WritePose (skipping >100-unit teleports), and restores poses via RestorePoses before the next tick.
typedef void (*EntityModelFn)(BYTE* entity);
typedef void (*SetTransformFn)(void* model, const float* matrix);
struct Model {
    BYTE* entity; UINT32 tickNumber; bool both; float before[16], tick[16];
    float* pose[2];                 // all matrices of the tick before and of the tick: blend matrices, then bone matrices
    int poseCapacity, poseCount;    // matrices
    float* blend; float* bones;     // where they live
    int blendCount, boneCount;
    bool poseBoth, poseMoves;
    BYTE* listed;                   // a model that is not an entity's own: the model (see PoseThere)
    float poseStep; int poseCuts;   // the most a bone moved in the step before (below 0: not known), cuts in a row (see PoseCut)
    int turnCutsTold;               // lines of PoseCutRule's quarter turns (6 a model)
};
static Model models[4096];
static Model* posed[2048];          // models whose bones are not the tick's own now
static bool PoseThere(Model* m);
static int posedCount = 0;
static EntityModelFn realEntityModel = nullptr;   // exe+0x4c6d90
static LONG modelsKept = 0, modelsMoved = 0, posesWritten = 0;

static void KeepPose(Model* m, BYTE* instance) {
    float* blend = *(float**)(instance + 0xa0);
    float* bones = *(float**)(instance + 0xb0);
    int blendCount = *(INT32*)(instance + 0xa8), boneCount = *(INT32*)(instance + 0xb8);
    if (!blend || blendCount <= 0 || blendCount > 512) { blend = nullptr; blendCount = 0; }
    if (!bones || boneCount <= 0 || boneCount > 512) { bones = nullptr; boneCount = 0; }
    int total = blendCount + boneCount;
    m->poseBoth = false;
    if (!total) {
        m->poseCount = 0;
        return;
    }
    if (total > m->poseCapacity) {
        free(m->pose[0]); free(m->pose[1]);
        m->pose[0] = (float*)malloc((size_t)total * 64);
        m->pose[1] = (float*)malloc((size_t)total * 64);
        m->poseCapacity = m->pose[0] && m->pose[1] ? total : 0;
        m->poseCount = 0;
        if (!m->poseCapacity) return;
    }
    bool same = m->both && m->poseCount == total && m->blend == blend && m->bones == bones && m->blendCount == blendCount;
    float* prev = m->pose[0]; m->pose[0] = m->pose[1]; m->pose[1] = prev;
    if (blendCount) memcpy(m->pose[1], blend, (size_t)blendCount * 64);
    if (boneCount) memcpy(m->pose[1] + blendCount * 16, bones, (size_t)boneCount * 64);
    m->blend = blend; m->bones = bones; m->blendCount = blendCount; m->boneCount = boneCount; m->poseCount = total;
    m->poseBoth = same;
    m->poseMoves = same && memcmp(m->pose[0], m->pose[1], (size_t)total * 64) != 0;
}

// Skip blending individual skin/bone matrices that scale-hide or rotate >90 deg in a single tick (mask2 bit 9).
// The engine hides sub-meshes (such as limbs during vehicle/jetpack transitions) by shrinking their matrix by ~100x
// and parking it at an offset. Interpolating across a >=10x scale jump or a single-matrix >90 deg rotation stretches
// vertices across the model; TickOwn detects either condition so those matrices snap to the current tick's pose while
// the rest of the skeleton interpolates normally.
static const int turning[9] = { 0, 1, 2, 4, 5, 6, 8, 9, 10 };      // (the turning part, rows or columns alike)
static LONG partsShown = 0, partsTurned = 0;

static bool QuarterTurn(const float* a, const float* b) {
    float aa = 0.0f, bb = 0.0f, ab = 0.0f;
    for (int k = 0; k < 9; k++) {
        float x = a[turning[k]], y = b[turning[k]];
        aa += x * x; bb += y * y; ab += x * y;
    }
    if (aa < 1e-12f || bb < 1e-12f || aa < 0.01f * bb || bb < 0.01f * aa) return false;
    return 3.0f * ab < sqrtf(aa * bb);              // (the turn's cosine (tr - 1) / 2 below 0: tr = 3 ab / |a| |b| below 1)
}

static bool ShownOrHidden(const float* a, const float* b) {
    float la = 0.0f, lb = 0.0f;
    for (int k = 0; k < 9; k++) {
        la += a[turning[k]] * a[turning[k]];
        lb += b[turning[k]] * b[turning[k]];
    }
    return la < 0.01f * lb || lb < 0.01f * la;      // (squares: ten times in length)
}

// 512: the tick's own for this matrix in the tick's pictures (counted).
static bool TickOwn(const float* a, const float* b) {
    if (ShownOrHidden(a, b)) { partsShown++; return true; }
    if (QuarterTurn(a, b)) { partsTurned++; return true; }
    return false;
}

static void WritePose(Model* m, bool putBack = true) {
    const float* a = m->pose[0];
    const float* b = m->pose[1];
    bool parts = (mask2 & 512) != 0;
    skinning = true;
    for (int i = 0; i < m->blendCount; i++) {
        if (parts && TickOwn(a + i * 16, b + i * 16)) memcpy(m->blend + i * 16, b + i * 16, 64);
        else BlendAffine(a + i * 16, b + i * 16, where[kPose], m->blend + i * 16);
    }
    skinning = false;
    a += m->blendCount * 16; b += m->blendCount * 16;
    for (int i = 0; i < m->boneCount; i++) {
        if (parts && TickOwn(a + i * 16, b + i * 16)) memcpy(m->bones + i * 16, b + i * 16, 64);
        else BlendAffine(a + i * 16, b + i * 16, where[kPose], m->bones + i * 16);
    }
    if (!putBack) return;                                   // (a piece of a crate: see DebrisSkinned)
    bool listed = false;
    for (int i = 0; i < posedCount && !listed; i++) listed = posed[i] == m;
    if (!listed && posedCount < 2048) posed[posedCount++] = m;
    posesWritten++;
}

// Before a tick: every model's bones as the tick before left them.
static void RestorePoses() {
    __try {
        for (int i = 0; i < posedCount; i++) {
            Model* m = posed[i];
            if (m->listed && !PoseThere(m)) continue;       // (an effect's model that ended since: its arrays are not its own any more)
            if (m->blendCount) memcpy(m->blend, m->pose[1], (size_t)m->blendCount * 64);
            if (m->boneCount) memcpy(m->bones, m->pose[1] + m->blendCount * 16, (size_t)m->boneCount * 64);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    posedCount = 0;
}

static Model* ModelSlot(BYTE* entity) {
    UINT32 start = (UINT32)(((UINT64)entity >> 4) * 0x9E3779B97F4A7C15ull >> 52);
    Model* stale = nullptr;
    for (UINT32 i = 0; i < 12; i++) {
        Model* m = &models[(start + i) & 4095];
        if (m->entity == entity) return m;
        if (!stale && (!m->entity || tickNumber - m->tickNumber > 2)) stale = m;
    }
    if (stale) {
        for (int i = 0; i < posedCount; i++)
            if (posed[i] == stale) return nullptr;      // (still to be put back: not reused in this step)
        stale->entity = entity;
        stale->listed = nullptr;
        stale->tickNumber = 0;
        stale->both = false;
        stale->poseBoth = false;
        stale->poseCount = 0;
        stale->turnCutsTold = 0;
    }
    return stale;
}

// Non-entity animated model bone interpolation (mask2 bit 7, with mask 1024).
// Cutscene actors and standalone animated models (e.g., the Crash 1 100% ending bird and riders) are driven solely by
// their bones without passing through EntityModel. Redirecting both call sites of CHavokAnimationUpdate's request
// function (exe+0x157e30, called at 0x16f741 and 0x157f06) to AnimRequest records animated models updated on ticks
// outside VFX/GUI updates (shortLived == 0, avoiding short-lived effect models freed between ticks). KeepLoosePoses
// snapshots bones for models not already owned by EntityModel (owner+0xb0 != model), WriteLoosePoses interpolates
// them after verifying via PoseThere that the instance's matrix buffers still match, and RestorePoses restores them.
typedef INT32 (*AnimRequestFn)(void* update, BYTE* model, INT32 number);
static AnimRequestFn realAnimRequest = nullptr;     // exe+0x157e30
static BYTE* requested[2048];                       // the models that asked in the tick `requestTick`
static int requestCount = 0;
static UINT32 requestTick = 0;
static Model* poseList[2048];
static int poseCount = 0;
static UINT32 poseTick = 0;
static LONG loosePosesKept = 0, loosePosesGone = 0, loosePosed = 0, loosePosesCut = 0, entityPosesCut = 0, cutsTold = 0;

static INT32 AnimRequest(void* update, BYTE* model, INT32 number) {
    INT32 slot = realAnimRequest(update, model, number);
    if (gated && !drawingOnly && !shortLived && (mask2 & 128) && model) {
        if (requestTick != tickNumber) { requestTick = tickNumber; requestCount = 0; }
        if (requestCount < 2048) requested[requestCount++] = model;
    }
    return slot;
}

// Xbox build: Steam 0x157e30 (3 args) is inlined into 0x149d60 (= Steam 0x157ed0, 2 args: model, flag -> void).
typedef void (*XboxAnimRequestFn)(BYTE* model, BYTE flag);
static XboxAnimRequestFn realXboxAnimRequest = nullptr;
static void XboxAnimRequest(BYTE* model, BYTE flag) {
    realXboxAnimRequest(model, flag);
    if (gated && !drawingOnly && !shortLived && (mask2 & 128) && model) {
        if (requestTick != tickNumber) { requestTick = tickNumber; requestCount = 0; }
        if (requestCount < 2048) requested[requestCount++] = model;
    }
}

static bool PoseThere(Model* m) {
    __try {
        BYTE* instance = *(BYTE**)(m->listed + 0x28);
        if (!instance) return false;
        if (m->blendCount && (*(float**)(instance + 0xa0) != m->blend || *(INT32*)(instance + 0xa8) != m->blendCount)) return false;
        if (m->boneCount && (*(float**)(instance + 0xb0) != m->bones || *(INT32*)(instance + 0xb8) != m->boneCount)) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Pose discontinuity / teleport cut detection (applied to both entity and non-entity models after KeepPose).
// Flags a pose cut if the maximum per-bone translation exceeds 100 units AND exceeds 3 * previousStep + 50 (or the
// prior step is unknown), allowing steady fast motion (>100 u/tick) to interpolate while blocking sudden cutscene
// teleports from smearing across frames. Up to 2 consecutive cut ticks preserve the prior velocity reference.
static float PoseStep(const Model* m) {
    int first = m->boneCount ? m->blendCount : 0, count = m->boneCount ? m->boneCount : m->blendCount;
    const float* a = m->pose[0] + first * 16;
    const float* b = m->pose[1] + first * 16;
    float most = 0.0f;
    for (int i = 0; i < count; i++, a += 16, b += 16) {
        bool rows = b[3] == 0.0f && b[7] == 0.0f && b[11] == 0.0f;      // (the position part, as BlendAffine tells it)
        for (int k = 0; k < 3; k++) {
            float change = fabsf(b[rows ? 12 + k : 3 + k * 4] - a[rows ? 12 + k : 3 + k * 4]);
            if (change > most) most = change;
        }
    }
    return most;
}

static bool PoseCut(Model* m, float* told) {
    float step = PoseStep(m);
    bool known = m->poseStep >= 0.0f;
    bool cut = step > 100.0f && !(known && step <= 3.0f * m->poseStep + 50.0f);
    if (cut && known && m->poseCuts < 2) {
        m->poseCuts++;
    } else {
        m->poseStep = step;
        m->poseCuts = 0;
    }
    *told = step;
    return cut;
}

// Whole-model pose flip detection (mask2 bit 10).
// Certain animation transitions (such as exiting a jetpack pod) swap arm/limb orientations by >90 deg across many
// skinning matrices in a single tick. If kTurnCut (4) or more skinning matrices turn >90 deg in one step, treat
// the step as a pose cut for the whole model; fewer than kTurnCut matrices are handled per-matrix by TickOwn (bit 9).
static const int kTurnCut = 4;
static LONG posesTurnedAround = 0, turnsTold = 0;

static int TurnedAround(const Model* m, int* first) {
    const float* a = m->pose[0];
    const float* b = m->pose[1];
    int count = 0;
    for (int i = 0; i < m->blendCount; i++, a += 16, b += 16)
        if (QuarterTurn(a, b) && !count++) *first = i;
    return count;
}

static void EntityName(BYTE* entity, char* out, int size) {
    out[0] = 0;
    __try {
        const char* name = *(const char**)(entity + 128);
        int i = 0;
        for (; name && i < size - 1 && name[i]; i++) out[i] = name[i];
        out[i] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
    }
}

// Right after KeepPose, for an entity's model and for one that is no entity's own.
static void PoseCutRule(Model* m, bool loose) {
    if (!m->poseBoth) {
        m->poseStep = -1.0f;
        m->poseCuts = 0;
        return;
    }
    int first = -1, turned = (mask2 & 1024) && m->blendCount ? TurnedAround(m, &first) : 0;
    if (turned && turnsTold < 300 && m->turnCutsTold < 6) {
        turnsTold++;
        m->turnCutsTold++;
        char name[64];
        if (loose) name[0] = 0; else EntityName(m->entity, name, sizeof(name));
        Log("sim tick: bones: tick %u, %s %p %s: %d of %d skin matrices turned more than a quarter turn in the step (the first %d): %s",
            tickNumber, loose ? "a loose model" : "an entity's model", loose ? (void*)m->listed : (void*)m->entity, name,
            turned, m->blendCount, first, turned >= kTurnCut ? "a cut, not blended" : "those the tick's own");
    }
    if (turned >= kTurnCut) {
        m->poseBoth = false;
        m->poseStep = -1.0f;                                // (the step after is measured as after any cut)
        m->poseCuts = 0;
        posesTurnedAround++;
        return;
    }
    float before = m->poseStep, step = 0.0f;
    bool cut = PoseCut(m, &step);
    if (cut) {
        m->poseBoth = false;
        if (loose) loosePosesCut++; else entityPosesCut++;
    }
    if (step > 100.0f && cutsTold < 80) {
        cutsTold++;
        Log("sim tick: bones: tick %u, %s model %p: the most a bone moved in the step %.1f (in the step before %.1f): %s",
            tickNumber, loose ? "a loose" : "an entity's", loose ? (void*)m->listed : (void*)m->entity, step, before, cut ? "a cut, not blended" : "blended");
    }
}

// A tick's own draw, before anything is written: the bones of the tick.
static void KeepLoosePoses() {
    poseCount = 0;
    poseTick = tickNumber;
    if (!(mask2 & 128) || !(mask & 1024) || requestTick != tickNumber) return;
    __try {
        for (int i = 0; i < requestCount && poseCount < 2048; i++) {
            BYTE* item = requested[i];
            BYTE* owner = *(BYTE**)(item + 0x20);
            if (owner && owner[0xb9] && *(BYTE**)(owner + 0xb0) == item) continue;
            BYTE* instance = *(BYTE**)(item + 0x28);
            if (!instance) continue;
            Model* m = ModelSlot(item + 1);
            if (!m || m->tickNumber == tickNumber) continue;    // (the second: it asked twice in this tick)
            m->both = m->tickNumber + 1 == tickNumber && m->listed == item;
            m->tickNumber = tickNumber;
            m->listed = item;
            KeepPose(m, instance);
            loosePosesKept++;
            PoseCutRule(m, true);
            if (m->poseBoth) poseList[poseCount++] = m;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        poseCount = 0;
    }
}

// A picture, after Place: those bones at the picture's moment.
static void WriteLoosePoses() {
    if (poseTick != tickNumber || !poseCount || where[kPose] == 1.0f) return;
    __try {
        for (int i = 0; i < poseCount; i++) {
            Model* m = poseList[i];
            if (!m->poseMoves) continue;
            if (drawingOnly && !PoseThere(m)) { loosePosesGone++; continue; }
            WritePose(m);
            loosePosed++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void EntityModel(BYTE* entity) {
    realEntityModel(entity);
    if (!gated) return;
    __try {
        if (placedFor != serial) {                      // a tick's own draw starts
            if (!drawingOnly && camerasOf == tickNumber && cameraCount) {
                CheckLentCameras();                         // (kept at the effects' second phase)
            } else KeepCameras();
            Place();
            BlendCameras();
            if (!drawingOnly) KeepVisual();             // (the visual data: see BlendVisual)
            BlendVisual();
            if (!drawingOnly) KeepLoosePoses();
            WriteLoosePoses();
        }
        if (!(mask & (512 | 1024)) || !entity[0xb9]) return;
        BYTE* model = *(BYTE**)(entity + 0xb0);
        BYTE* instance = model ? *(BYTE**)(model + 0x28) : nullptr;
        if (!instance) return;
        Model* m = ModelSlot(entity);
        if (!m) return;
        if (!drawingOnly && m->tickNumber != tickNumber) {
            m->both = m->tickNumber + 1 == tickNumber;
            if (m->both) memcpy(m->before, m->tick, sizeof(m->before));
            memcpy(m->tick, instance + 0x30, sizeof(m->tick));
            m->tickNumber = tickNumber;
            modelsKept++;
            if (mask & 1024) { KeepPose(m, instance); PoseCutRule(m, false); } else m->poseBoth = false;
        }
        if (!m->both || m->tickNumber != tickNumber || (where[kModel] == 1.0f && where[kPose] == 1.0f)) return;
        if ((mask & 1024) && m->poseBoth && m->poseMoves) WritePose(m);
        if (!(mask & 512)) return;
        if (memcmp(m->before, m->tick, sizeof(m->tick)) == 0) return;
        int at = m->tick[3] == 0.0f && m->tick[7] == 0.0f && m->tick[11] == 0.0f ? 12 : 3, step = at == 12 ? 1 : 4;
        for (int k = 0; k < 3; k++) {
            if (fabsf(m->tick[at + k * step] - m->before[at + k * step]) > 100.0f) return;
        }
        float moved[16];
        BlendAffine(m->before, m->tick, where[kModel], moved);
        ((SetTransformFn)(Exe::AtZ(base, 0x17a420)))(model, moved);
        modelsMoved++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Broken-crate debris interpolation (mask 134217728).
// CVfxDrawDebrisOperator::update (exe+0x30ee50, vtable +0xa0) runs during every VFX update and copies physics-body
// transforms (which only advance on simulation ticks) to either:
//  - rigid debris models via 0x17a420 at exe+0x30f0f3 (hooked by DebrisModel), or
//  - CSkinnedModelInstance debris (such as crate planks, checked against [exe+0x1a9fae8] at 0x30eeb2) via
//    0x11e850 at exe+0x30eec3 -> 0x1528d0 -> 0x7db780 (hooked by DebrisSkinned).
// Both hooks snapshot per-tick transforms/bones and interpolate directly on each update (no deferred restore is
// needed because the operator overwrites all matrices on every call and debris effects can be freed between ticks).
struct Piece {
    BYTE* model;
    UINT32 tickNumber;                   // the tick "tick" is of
    bool both;                           // "before" is the tick before it
    float before[16], tick[16];
};
static Piece pieces[256];
static LONG piecesMoved = 0;

static void DebrisModel(BYTE* model, const float* matrix) {
    SetTransformFn real = (SetTransformFn)(Exe::AtZ(base, 0x17a420));
    if (!gated || !(mask & 134217728) || !model) {
        real(model, matrix);
        return;
    }
    Piece* p = nullptr;
    Piece* stale = nullptr;
    UINT32 slot = (UINT32)(((UINT64)model >> 4) * 2654435761u) % 256;
    for (int i = 0; i < 16 && !p; i++) {
        Piece* candidate = &pieces[(slot + i) % 256];
        if (candidate->model == model) p = candidate;
        else if (!stale && (!candidate->model || tickNumber - candidate->tickNumber > 120)) stale = candidate;
    }
    if (!p) {
        if (!stale) {
            real(model, matrix);
            return;
        }
        p = stale;
        p->model = model;
        p->tickNumber = tickNumber - 2;
        p->both = false;
    }
    if (!drawingOnly) {
        if (p->tickNumber != tickNumber) {
            p->both = p->tickNumber + 1 == tickNumber;
            if (p->both) memcpy(p->before, p->tick, sizeof(p->before));
            p->tickNumber = tickNumber;
        }
        memcpy(p->tick, matrix, sizeof(p->tick));           // (a later update of the same tick has the newer state)
    }
    int at = matrix[3] == 0.0f && matrix[7] == 0.0f && matrix[11] == 0.0f ? 12 : 3, step = at == 12 ? 1 : 4;
    bool jumped = false;                                    // (put somewhere else in the step: not a movement to blend)
    for (int k = 0; k < 3; k++) jumped = jumped || fabsf(p->tick[at + k * step] - p->before[at + k * step]) > 100.0f;
    if (!p->both || p->tickNumber != tickNumber || jumped || memcmp(p->before, p->tick, sizeof(p->tick)) == 0) {
        real(model, matrix);
        return;
    }
    float at_ = where[kModel];
    if (!drawingOnly) {
        double part = (tickEntry - stepTime) / kStep;
        if (part < 0.0) part = 0.0;
        at_ = (float)(part > 1.0 ? 1.0 : part);
    }
    float moved[16];
    BlendAffine(p->before, p->tick, at_, moved);
    real(model, moved);
    piecesMoved++;
}

// VFX bolt point transform interpolation (mask 268435456).
// CVfxBolt::update (exe+0x329d80, vtable +0xd0) queries its bolt point ([bolt+0x100]) via 0x4e01f0 at exe+0x329dd4
// and submits the matrix to 0xaafbd0. Hooking 0x329dd4 snapshots per-tick matrices by bolt point and writes the
// interpolated transform into the caller's temporary matrix so attached effects move smoothly with entity models.
typedef bool (*BoltMatrixFn)(void* point, float* matrix, BYTE* flags);
struct Bolt {
    void* point;
    UINT32 tickNumber;                   // the tick "tick" is of
    bool both;                           // "before" is the tick before it
    float before[16], tick[16];
    UINT32 bornTick;                     // BoltMatrix: the tick its place began anew (first seen, or put somewhere else)
    UINT32 standTick;                    // BoltMatrix: the last tick it was drawn as it stood within two ticks of that
    bool stepKnown;                      // "stepBefore" is the step from the tick before "before" to "before"
    float stepBefore;                    // (SomewhereElse: a step over 100 is a movement only if it goes on from this one)
    bool lateSet;                        // BoltTake: "late" is what the pictures between this tick and the next found
    float late[16];
};
static Bolt bolts[1024];
static LONG boltsAsked = 0, boltsMoved = 0, boltsPut = 0;   // (boltsPut: a step over 100 that did not go on, SomewhereElse)

static bool BoltBlend(Bolt* b, float* matrix, bool result);
static bool BoltMatrixInner(void* point, float* matrix, BYTE* flags);

// Bolt teleport vs. high-speed projectile classification (mask2 bit 17).
// 0xaafbd0 compares per-frame bolt speed against kTeleportSpeed (75000 u/s, exe+0x166ea8c); exceeding it sets
// flag 4 at bolt+0xe8 and causes trail operators (0xaad7e0, from 0xa36470) to drop all trail vertices.
// Fast projectiles (e.g., plane rockets at ~266 u/tick = 16000 u/s) exceed a naive 100 u/axis cut and, if left
// unblended at high FPS, move 266 u in a single 2 ms frame (>75000 u/s) and lose their trails.
// SomewhereElse allows steps >100 u/axis up to kTeleportSpeed/60 (~1250 u/tick) only when continuous with the
// prior step (<= 3 * stepBefore + 50) or on the first step out of a stationary spawn (standTick), while cutting
// true script teleports.
static const float kTeleportSpeed = 75000.0f;  // 0xaafbd0's limit (0x166ea8c), units a second
static float BoltStep(const float* before, const float* tick) {
    int at = tick[3] == 0.0f && tick[7] == 0.0f && tick[11] == 0.0f ? 12 : 3, step = at == 12 ? 1 : 4;
    float moved2 = 0.0f;
    for (int k = 0; k < 3; k++) {
        float d = tick[at + k * step] - before[at + k * step];
        moved2 += d * d;
    }
    return sqrtf(moved2);
}
static bool SomewhereElse(const Bolt* b) {
    const float* before = b->before;
    const float* tick = b->tick;
    int at = tick[3] == 0.0f && tick[7] == 0.0f && tick[11] == 0.0f ? 12 : 3, step = at == 12 ? 1 : 4;
    if (mask2 & 131072) {
        float moved = BoltStep(before, tick), limit = kTeleportSpeed * (float)(kStep / 8192.0);
        if (!(moved < limit)) return true;
        bool over = false;
        for (int k = 0; k < 3; k++) over = over || fabsf(tick[at + k * step] - before[at + k * step]) > 100.0f;
        if (!over || (b->standTick && b->standTick + 1 == tickNumber)) return false;  // (it stood since it began: its first step)
        if (b->stepKnown && moved <= 3.0f * b->stepBefore + 50.0f) return false;
        boltsPut++;
        return true;
    }
    for (int k = 0; k < 3; k++)
        if (fabsf(tick[at + k * step] - before[at + k * step]) > 100.0f) return true;
    return false;
}


static bool BoltMatrix(void* point, float* matrix, BYTE* flags) {
    bool result = BoltMatrixInner(point, matrix, flags);
    return result;
}

static bool BoltKeep(void* point, float* matrix, bool result);
static bool BoltMatrixInner(void* point, float* matrix, BYTE* flags) {
    bool result = ((BoltMatrixFn)(Exe::AtZ(base, 0x4e01f0)))(point, matrix, flags);
    return BoltKeep(point, matrix, result);
}

// What a bolt point gave (result, matrix) kept per tick under the key `point`, and the caller's copy made the blend for
// the picture's moment (BoltMatrix; SpecialBoltTake with the bolt itself as the key).
static bool BoltKeep(void* point, float* matrix, bool result) {
    if (!result || !gated || !(mask & 268435456) || !point || !matrix) return result;
    boltsAsked++;
    Bolt* b = nullptr;
    Bolt* stale = nullptr;
    UINT32 slot = (UINT32)(((UINT64)point >> 4) * 0x9E3779B97F4A7C15ull >> 54);
    for (UINT32 i = 0; i < 12 && !b; i++) {
        Bolt* candidate = &bolts[(slot + i) & 1023];
        if (candidate->point == point) b = candidate;
        else if (!stale && (!candidate->point || tickNumber - candidate->tickNumber > 2)) stale = candidate;
    }
    if (!b) {
        if (!stale) {
            return result;
        }
        b = stale;
        b->point = point;
        b->tickNumber = tickNumber - 2;
        b->both = b->stepKnown = false;
        b->bornTick = b->standTick = 0;
    }
    // Late-updated bolt points (mask2 bit 17): bolts whose point updates after VFX phase 1 would expose S(n) on
    // draw-only frames before the next tick sees it. Capture first-seen draw-only state for newly spawned bolts and
    // hold unblended bolts at their tick snapshot between ticks.
    if (drawingOnly && (mask2 & 131072) && b->tickNumber != tickNumber) {
        b->tickNumber = tickNumber;
        b->both = false;
        memcpy(b->tick, matrix, sizeof(b->tick));
    }
    if (!drawingOnly) {
        if (b->tickNumber != tickNumber) {
            bool went = b->both;                            // ("before" -> "tick" was a step of two ticks in a row)
            b->both = b->tickNumber + 1 == tickNumber;
            if (b->both) {
                b->stepKnown = went;
                if (went) b->stepBefore = BoltStep(b->before, b->tick);
                memcpy(b->before, b->tick, sizeof(b->before));
            }
            b->tickNumber = tickNumber;
        }
        memcpy(b->tick, matrix, sizeof(b->tick));           // (a later update of the same tick has the newer state)
    }
    bool kept = drawingOnly && (mask2 & 131072) && b->tickNumber == tickNumber;
    if (!b->both || b->tickNumber != tickNumber || memcmp(b->before, b->tick, sizeof(b->tick)) == 0) {
        if (!b->both) b->bornTick = tickNumber;
        if (tickNumber - b->bornTick <= 1) b->standTick = tickNumber;
        if (kept) memcpy(matrix, b->tick, sizeof(b->tick));
        return result;
    }
    if (SomewhereElse(b)) {
        b->bornTick = b->standTick = tickNumber;
        if (kept) memcpy(matrix, b->tick, sizeof(b->tick));
        return result;
    }
    return BoltBlend(b, matrix, result);
}

// Self-matrix VFX bolts (mask2 bit 16; e.g., Crash 3 biplane crosshair).
// In CVfxBolt::update (exe+0x329d80), when [[bolt+0x100]+0x30] == 1 the bolt skips 0x4e01f0 and submits its own
// simulation-written matrix (+0x10..+0x4f) directly to 0xaafbd0 at exe+0x329e3f (which updates +0x10..+0xbf via
// 0xaaa040, velocities +0x90/+0xa0, and flags +0xe8). Because the simulation updates this matrix late in the tick
// (after VFX phase 1), BoltTake runs 0xaafbd0 once with the game's matrix (saving state G), once with the blended
// matrix (saving state B for rendering), and RestoreOwnBolts restores any unchanged 16-byte lanes from B back to G
// at the start of the next frame without clobbering late simulation writes.
typedef UINT64 (*BoltTakeFn)(BYTE* bolt, void* to, float* matrix, float f);
static LONG ownBoltsTaken = 0, ownBoltsMoved = 0;
struct OwnBolt {
    BYTE* bolt;
    BYTE g[0xb0], b[0xb0];               // the bolt's +0x10 .. +0xbf after the game's own call (g) and after the blend's (b)
    UINT32 gFlags, bFlags;               // +0xe8
};
static OwnBolt ownBolts[64];
static int ownBoltCount = 0;

static void PutBackOwn(OwnBolt* o) {
    for (int k = 0; k < 0xb0; k += 16)
        if (memcmp(o->bolt + 0x10 + k, o->b + k, 16) == 0 && memcmp(o->g + k, o->b + k, 16) != 0)
            memcpy(o->bolt + 0x10 + k, o->g + k, 16);
    if (*(UINT32*)(o->bolt + 0xe8) == o->bFlags) *(UINT32*)(o->bolt + 0xe8) = o->gFlags;
}

static void RestoreOwnBolts() {
    __try {
        for (int i = 0; i < ownBoltCount; i++) PutBackOwn(&ownBolts[i]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    ownBoltCount = 0;
}

// On a tick frame, the simulation writes S(n) between VFX phase 1 and phase 2 (0x16a290). Reapply the blended
// state B right before phase 2 while capturing any lanes modified by the simulation into G for later restoration.
static void ReapplyOwnBolts() {
    if (drawingOnly) return;                                // (a tick's own picture only)
    __try {
        for (int i = 0; i < ownBoltCount; i++) {
            OwnBolt* o = &ownBolts[i];
            for (int k = 0; k < 0xb0; k += 16) {
                if (memcmp(o->bolt + 0x10 + k, o->b + k, 16) != 0) memcpy(o->g + k, o->bolt + 0x10 + k, 16);
                memcpy(o->bolt + 0x10 + k, o->b + k, 16);
            }
            UINT32* flags = (UINT32*)(o->bolt + 0xe8);
            if (*flags != o->bFlags) o->gFlags = *flags;
            *flags = o->bFlags;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}


static UINT64 BoltTake(BYTE* bolt, void* to, float* matrix, float f) {
    BoltTakeFn real = (BoltTakeFn)(Exe::AtZ(base, 0xaafbd0));
    if (!gated || !(mask2 & 65536) || !bolt || !matrix) return real(bolt, to, matrix, f);
    __try {
        BYTE* point = *(BYTE**)(bolt + 0x100);
        if (!point || *(INT32*)(point + 0x30) != 1) return real(bolt, to, matrix, f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return real(bolt, to, matrix, f);
    }
    ownBoltsTaken++;
    OwnBolt* o = nullptr;                                   // (this bolt's blend of the picture before, if it is still out)
    for (int i = 0; i < ownBoltCount && !o; i++)
        if (ownBolts[i].bolt == bolt) o = &ownBolts[i];
    __try {
        if (o) PutBackOwn(o);                               // (the game's own update starts from the game's own state)
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (o) *o = ownBolts[--ownBoltCount];
    Bolt* b = nullptr;
    Bolt* stale = nullptr;
    UINT32 slot = (UINT32)(((UINT64)bolt >> 4) * 0x9E3779B97F4A7C15ull >> 54);
    for (UINT32 i = 0; i < 12 && !b; i++) {
        Bolt* candidate = &bolts[(slot + i) & 1023];
        if (candidate->point == bolt) b = candidate;
        else if (!stale && (!candidate->point || tickNumber - candidate->tickNumber > 2)) stale = candidate;
    }
    if (!b) {
        if (!stale) return real(bolt, to, matrix, f);
        b = stale;
        b->point = bolt;
        b->tickNumber = tickNumber - 2;
        b->both = b->stepKnown = false;
        b->bornTick = b->standTick = 0;
        b->lateSet = false;
    }
    if (!drawingOnly) {
        if (b->tickNumber != tickNumber) {
            bool went = b->both;                            // ("before" -> "tick" was a step of two ticks in a row)
            b->both = b->tickNumber + 1 == tickNumber;
            if (b->both) {
                b->stepKnown = went;
                if (went) b->stepBefore = BoltStep(b->before, b->tick);
                memcpy(b->before, b->tick, sizeof(b->before));
            }
            b->tickNumber = tickNumber;
        }
        memcpy(b->tick, matrix, sizeof(b->tick));
        b->lateSet = false;
    } else if (!b->lateSet) {                               // (the first picture between: the game's late S(n), or the tick's own)
        memcpy(b->late, matrix, sizeof(b->late));
        b->lateSet = true;
    } else if (memcmp(matrix, b->late, sizeof(b->late)) != 0) {
        return real(bolt, to, matrix, f);                   // (something of every picture sets it: not a thing of ticks)
    }
    if (!b->both || b->tickNumber != tickNumber || memcmp(b->before, b->tick, sizeof(b->tick)) == 0) {
        return real(bolt, to, matrix, f);
    }
    if (SomewhereElse(b)) {
        return real(bolt, to, matrix, f);
    }
    if (ownBoltCount >= _countof(ownBolts)) return real(bolt, to, matrix, f);
    float blended[16];
    LONG movedBefore = boltsMoved;
    BoltBlend(b, blended, true);
    boltsMoved = movedBefore;                               // (counted as its own)
    UINT64 r = real(bolt, to, matrix, f);                   // the game's own update, as without the fix's blend
    o = &ownBolts[ownBoltCount];
    o->bolt = bolt;
    memcpy(o->g, bolt + 0x10, sizeof(o->g));
    o->gFlags = *(UINT32*)(bolt + 0xe8);
    real(bolt, to, blended, f);                             // the blend's, for the draw of this picture
    // Keep the game's derived velocities (+0x90/+0xa0) and teleport flags (+0xe8) from G; substituting the
    // backward delta (G -> blend) over a short frame dt would report spurious backward velocity / teleport flag 4.
    memcpy(bolt + 0x90, o->g + 0x80, 0x20);
    *(UINT32*)(bolt + 0xe8) = o->gFlags;
    memcpy(o->b, bolt + 0x10, sizeof(o->b));
    o->bFlags = *(UINT32*)(bolt + 0xe8);
    ownBoltCount++;
    ownBoltsMoved++;
    return r;
}

// Ground, water-vehicle, and land-vehicle VFX bolts (mask2 bit 11).
// CVfxGroundBolt (0x329ec0 -> 0xc003b0, call 0xaafbd0 at exe+0x329faa), CVfxWaterVehicleWaterCollisionBolt
// (0x32a3f0 -> 0x4c2a70 -> 0xbfff80, call 0xaafbd0 at exe+0x32a48f, e.g., jetski wake spray), and
// CVfxLandVehicleMaterialCollisionBolt (0x32a000, +0xb0 matrix, call 0xaafbd0 at exe+0x32a19d, bikes) bypass
// 0x4e01f0 and submit tick-rate matrices directly to 0xaafbd0. Hooking those three call sites (leaving the
// ground-bolt identity reset at 0x329fda untouched) interpolates a local copy through BoltKeep keyed by bolt*.
static LONG specialAsked[3] = { 0, 0, 0 }, specialMoved[3] = { 0, 0, 0 };   // the ground's, the water vehicle's, the land vehicle's
static UINT64 SpecialBoltTake(int kind, BYTE* bolt, void* to, float* matrix, float f) {
    BoltTakeFn real = (BoltTakeFn)(Exe::AtZ(base, 0xaafbd0));
    if (!gated || !(mask2 & 2048) || !(mask & 268435456) || !bolt || !matrix) return real(bolt, to, matrix, f);
    float copy[16];
    __try {
        memcpy(copy, matrix, sizeof(copy));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return real(bolt, to, matrix, f);
    }
    InterlockedIncrement(&specialAsked[kind]);
    LONG movedBefore = boltsMoved, askedBefore = boltsAsked;
    BoltKeep(bolt, copy, true);
    if (boltsMoved != movedBefore) InterlockedIncrement(&specialMoved[kind]);
    boltsMoved = movedBefore;                               // (counted as their own)
    boltsAsked = askedBefore;
    return real(bolt, to, copy, f);
}
static UINT64 GroundBoltTake(BYTE* bolt, void* to, float* matrix, float f) { return SpecialBoltTake(0, bolt, to, matrix, f); }
static UINT64 WaterBoltTake(BYTE* bolt, void* to, float* matrix, float f) { return SpecialBoltTake(1, bolt, to, matrix, f); }
static UINT64 LandBoltTake(BYTE* bolt, void* to, float* matrix, float f) { return SpecialBoltTake(2, bolt, to, matrix, f); }

// The blend for the picture's moment into the caller's copy (BoltMatrix, BoltTake).
static bool BoltBlend(Bolt* b, float* matrix, bool result) {
    float moment = where[kModel];
    if (!drawingOnly) {                                     // (the tick's own picture is not placed yet: as Place will, with mask 33554432)
        double part = (tickEntry - stepTime) / kStep;
        if (part < 0.0) part = 0.0;
        moment = (float)(part > 1.0 ? 1.0 : part);
    }
    float moved[16];
    BlendAffine(b->before, b->tick, moment, moved);
    memcpy(matrix, moved, sizeof(moved));
    boltsMoved++;
    return result;
}

// Physics-body VFX particle interpolation (mask 1073741824).
// CVfxPhysicsShapeOperator::update (exe+0x30f2c0, vtable 0x13ae298 +0xa0) writes each particle's physics body
// transform into particle+0x20 via 0x7db780 at exe+0x30f356. Hooking 0x30f356 snapshots per-tick transforms keyed
// by matrix* and body ID ([particle]), interpolating across draw-only frames unless the slot changed body or jumped
// >100 units.
typedef void (*BodyMatrixFn)(void* transform, float* matrix);
struct Shape {
    float* matrix;                       // the particle's matrix (particle+0x20): the key
    INT32 body;                          // the particle's body ([particle]) when "tick" was kept
    UINT32 tickNumber;                   // the tick "tick" is of
    bool both;                           // "before" is the tick before it, of the same body
    float before[16], tick[16];
};
static Shape shapes[4096];
static LONG shapesAsked = 0, shapesMoved = 0;

static void ShapeMatrix(void* transform, float* matrix) {
    ((BodyMatrixFn)(Exe::AtZ(base, 0x7db780)))(transform, matrix);
    if (!gated || !(mask & 1073741824) || !matrix) return;
    shapesAsked++;
    __try {
        Shape* s = nullptr;
        Shape* stale = nullptr;
        UINT32 slot = (UINT32)(((UINT64)matrix >> 4) * 0x9E3779B97F4A7C15ull >> 52);
        for (UINT32 i = 0; i < 12 && !s; i++) {
            Shape* candidate = &shapes[(slot + i) & 4095];
            if (candidate->matrix == matrix) s = candidate;
            else if (!stale && (!candidate->matrix || tickNumber - candidate->tickNumber > 2)) stale = candidate;
        }
        INT32 body = *(INT32*)((BYTE*)matrix - 0x20);
        if (!s) {
            if (!stale) return;
            s = stale;
            s->matrix = matrix;
            s->body = body;
            s->tickNumber = tickNumber - 2;
            s->both = false;
        }
        if (!drawingOnly) {
            if (s->tickNumber != tickNumber) {
                s->both = s->tickNumber + 1 == tickNumber && s->body == body;
                if (s->both) memcpy(s->before, s->tick, sizeof(s->before));
                s->tickNumber = tickNumber;
                s->body = body;
            }
            memcpy(s->tick, matrix, sizeof(s->tick));       // (a later update of the same tick has the newer state)
        }
        if (!s->both || s->tickNumber != tickNumber || s->body != body || memcmp(s->before, s->tick, sizeof(s->tick)) == 0) return;
        int at = s->tick[3] == 0.0f && s->tick[7] == 0.0f && s->tick[11] == 0.0f ? 12 : 3, step = at == 12 ? 1 : 4;
        for (int k = 0; k < 3; k++)
            if (fabsf(s->tick[at + k * step] - s->before[at + k * step]) > 100.0f) return;     // (put somewhere else in the step)
        float moment = where[kModel];
        if (!drawingOnly) {                                 // (the tick's own picture is not placed yet: as Place will, with mask 33554432)
            double part = (tickEntry - stepTime) / kStep;
            if (part < 0.0) part = 0.0;
            moment = (float)(part > 1.0 ? 1.0 : part);
        }
        float moved[16];
        BlendAffine(s->before, s->tick, moment, moved);
        memcpy(matrix, moved, sizeof(moved));
        shapesMoved++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

typedef void (*SkinnedFn)(BYTE* model);
static LONG skinnedAtTicks = 0, skinnedInBetween = 0, skinnedWritten = 0, skinnedTold = 0;

static void DebrisSkinned(BYTE* model) {
    ((SkinnedFn)(Exe::AtZ(base, 0x11e850)))(model);
    if (!gated || !(mask & 134217728) || !model) return;
    __try {
        BYTE* instance = *(BYTE**)(model + 0x28);
        if (!instance) return;
        Model* m = ModelSlot(model);
        if (!m) return;
        if (drawingOnly) skinnedInBetween++; else skinnedAtTicks++;
        if (!drawingOnly && m->tickNumber != tickNumber) {
            m->both = m->tickNumber + 1 == tickNumber;
            m->tickNumber = tickNumber;
            KeepPose(m, instance);
            if (skinnedTold < 3) {
                skinnedTold++;
                Log("sim tick: skinned piece model %p: blend matrices %d at %p, bone matrices %d at %p",
                    model, *(INT32*)(instance + 0xa8), *(void**)(instance + 0xa0), *(INT32*)(instance + 0xb8), *(void**)(instance + 0xb0));
            }
        }
        if (!m->both || m->tickNumber != tickNumber || !m->poseBoth || !m->poseMoves) return;
        // (the arrays as the model has them now: not those of the tick, should they have changed)
        float* blend = *(float**)(instance + 0xa0);
        float* bones = *(float**)(instance + 0xb0);
        int blendCount = *(INT32*)(instance + 0xa8), boneCount = *(INT32*)(instance + 0xb8);
        if ((m->blendCount && (blend != m->blend || blendCount != m->blendCount)) || (m->boneCount && (bones != m->bones || boneCount != m->boneCount))) return;
        if (!drawingOnly) {                                 // (the tick's own picture is not placed yet: as Place will, with mask 33554432)
            double part = (tickEntry - stepTime) / kStep;
            if (part < 0.0) part = 0.0;
            where[kPose] = (float)(part > 1.0 ? 1.0 : part);
        }
        WritePose(m, false);
        skinnedWritten++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Per-frame foliage wind updates (mask 536870912).
// CWindManager::update (exe+0x50e300, called at exe+0x16a30e) passes clock+0x24 in seconds to 0x2e3870(wind, time)
// for each wind (+0x10 count, +0x20 array), advancing wind sway sums (+0xb4..+0xd8) and updating shader constants
// ([wind+0x18]). Running 0x2e3870 on draw-only frames (and at tickEntry in TickWind) smooths plant sway while
// keeping two per-call behaviors equivalent to 60 Hz:
//  - gust roll (0x300820 against _gustFrequency at [wind+0x10]+0x540): temporarily scale frequency by dt * 60;
//  - global-wind blend (0x319270 when [wind+0x108] != null): restore +0x38/+0x5c/+0x60/+0x64 after draw-only calls.
typedef void (*WindFn)(BYTE* wind, float time);
static UINT32 windTicks = 0;             // the game time (as clock+0x24) the winds were last taken to
static LONG windsAtTicks = 0, windsInBetween = 0;
static INT32 windsTold = -1;

static bool Winds(BYTE* manager, UINT32 gameTicks, bool tick) {
    __try {
        if (!manager || *(BYTE**)manager != Exe::AtZ(base, 0x13cbec0) || gameTicks == 0xffffffffu) return false;
        INT32 count = *(INT32*)(manager + 0x10);
        BYTE** winds = *(BYTE***)(manager + 0x20);
        if (count < 0 || count > 64 || (count && !winds)) return false;
        if (windTicks > gameTicks && windTicks - gameTicks <= 300) gameTicks = windTicks;   // (never back by a rounding)
        windTicks = gameTicks;
        float time = (float)(INT64)gameTicks * (1.0f / 8192.0f);
        if (count != windsTold) {
            windsTold = count;
            for (INT32 i = 0; i < count && i < 4; i++) {
                BYTE* wind = winds[i];
                BYTE* parameters = wind ? *(BYTE**)(wind + 0x10) : nullptr;
                if (wind)
                    Log("sim tick: wind %d of %d at %p: gusts %d (frequency %.3f), follows a global wind %d, strength %.3f, %d materials",
                        (int)i, (int)count, wind, (int)wind[0x48], parameters ? *(float*)(parameters + 0x540) : -1.0f,
                        *(BYTE**)(wind + 0x108) ? 1 : 0, *(float*)(wind + 0x38), *(BYTE**)(wind + 0x28) ? *(INT32*)(*(BYTE**)(wind + 0x28) + 0x70) : -1);
            }
        }
        for (INT32 i = 0; i < count; i++) {
            BYTE* wind = winds[i];
            if (!wind) continue;
            BYTE* parameters = *(BYTE**)(wind + 0x10);
            float last = *(float*)(wind + 0x50), share = last == -1.0f ? 1.0f : (time - last) * 60.0f;
            if (!(share >= 0.0f)) share = 0.0f;
            if (share > 1.0f) share = 1.0f;
            float frequency = parameters ? *(float*)(parameters + 0x540) : 0.0f;
            bool follows = !tick && *(BYTE**)(wind + 0x108);
            float way[4] = { *(float*)(wind + 0x38), *(float*)(wind + 0x5c), *(float*)(wind + 0x60), *(float*)(wind + 0x64) };
            if (parameters) *(float*)(parameters + 0x540) = frequency * share;
            ((WindFn)(Exe::AtZ(base, 0x2e3870)))(wind, time);
            if (parameters) *(float*)(parameters + 0x540) = frequency;
            if (follows) {
                *(float*)(wind + 0x38) = way[0]; *(float*)(wind + 0x5c) = way[1];
                *(float*)(wind + 0x60) = way[2]; *(float*)(wind + 0x64) = way[3];
            }
        }
        if (tick) windsAtTicks++; else windsInBetween++;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;                                        // (not a second time in this iteration)
    }
}

static void TickWind(void* manager) {
    BYTE* clock = *(BYTE**)(Exe::AtZ(base, 0x1a61888));
    double since = tickEntry - stepTime;
    if (since < 0.0) since = 0.0;
    if (since > kStep) since = kStep;
    if (gated && clock && (mask & 536870912) && Winds((BYTE*)manager, *(UINT32*)(clock + 0x24) + (UINT32)since, true)) return;
    (*(UpdateFn*)(*(BYTE**)manager + Exe::Slot(0xb0)))(manager);
}

// Draw-only iteration: runs the five CRender draw stages (matching exe+0x16a37d..0x16abd3 without CNetwork/audio).
// With mask 65536, temporarily advances clock+0x24 (8192 Hz shader time) across stage 0 by up to one 60 Hz step
// so scrolling/animated shaders progress smoothly between ticks.
static void Draw(BYTE* clock, BYTE* render) {
    if (*(INT32*)(render + 0x80) != 0 || ((WindowFlagFn)(Exe::AtZ(base, 0x206190)))(render) || ((WindowFlagFn)(Exe::AtZ(base, 0x2061e0)))(render)) return;
    drawingOnly = true;
    Place();
    BlendCameras();
    RestoreVisual();                                        // (its update below sees the tick's own: see BlendVisual)
    Submit(clock);
    BlendVisual();
    WriteLoosePoses();
    UINT32 gameTicks = *(UINT32*)(clock + 0x24), pictureTicks = gameTicks;
    double since = (double)GameTime() - stepTime;
    if (since > 0.0) pictureTicks = gameTicks + (UINT32)(since < kStep ? since : kStep);
    if (mask & 536870912) Winds(*(BYTE**)(Exe::AtZ(base, 0x1a585f8)), pictureTicks, false);
    if (mask2 & 1) WavesAt((double)GameTime());
    if (mask & 65536) *(UINT32*)(clock + 0x24) = pictureTicks;
    ModelDtAt(*(UINT32*)(clock + 0x24));                    // (see ModelDtAt)
    MoviesAgain();
    ((FirstStageFn)(Exe::AtZ(base, 0x30e5d0)))(render, true);
    *(UINT32*)(clock + 0x24) = gameTicks;
    ((StageFn)(Exe::AtZ(base, 0x30f3e0)))(render);
    ((StageFn)(Exe::AtZ(base, 0x308980)))(render);
    ((StageFn)(Exe::AtZ(base, 0x30dc20)))(render);
    ((StageFn)(Exe::AtZ(base, 0x31e680)))(render);
    BYTE* visual = *(BYTE**)(Exe::AtZ(base, 0x1a58bb0));
    if (visual) visual[0x30] = 0;                           // as the frame's end does (16a4f1)
    drawingOnly = false;
    draws++;
}

// Front-end detection: title/menu screens load Crash1/C1_StartScreen/C1_StartScreen with an unpaused clock and
// no gameplay physics, so simulation gating stands aside to keep menus running natively at full frame rate.
// Inspects CStreamingLevelManager ([exe+0x1aa1f68], count +0x10, array +0x20, level path string +0x30): returns
// true if no levels are loaded or every loaded level path contains "StartScreen".
static char levelPath[96] = { 0 };       // the first loaded level's path, for the log


static bool FrontEnd() {
    __try {
        BYTE* manager = *(BYTE**)(Exe::AtZ(base, 0x1aa1f68));
        if (!manager) return false;
        UINT32 count = *(UINT32*)(manager + 0x10);
        BYTE** levels = *(BYTE***)(manager + 0x20);
        if (count > 64 || (count && !levels)) return false;
        for (UINT32 i = 0; i < count; i++) {
            const char* path = levels[i] ? *(const char**)(levels[i] + 0x30) : nullptr;
            if (!path) return false;
            if (i == 0 && strncmp(levelPath, path, sizeof(levelPath) - 1) != 0) strncpy_s(levelPath, path, _TRUNCATE);
            bool found = false;
            for (int k = 0; k < 200 && path[k] && !found; k++) found = _strnicmp(path + k, "StartScreen", 11) == 0;
            if (!found) return false;
        }
        if (count == 0) levelPath[0] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool Frame(void* client) {
    ULONGLONG ms = GetTickCount64();
    if (ms - flagChecked >= 250) {
        flagChecked = ms;
        on = GetFileAttributesA(flagPath) != INVALID_FILE_ATTRIBUTES;
        UINT32 wanted = kNoFileMask;                        // built-in interpolation bitmask (dxgi_proxy.cpp)
        wanted |= 2048;                                     // always interpolate one step behind (no extrapolation)
        if (wanted != mask) {
            mask = wanted;
            Log("sim tick: mask %u", mask);
        }
        wanted = kNoFileMask2;
        if (wanted != mask2) {
            mask2 = wanted;
            Log("sim tick: second mask %u", mask2);
        }
    }
    if (ms - told >= 30000 && ticks != toldTicks) {
        told = ms; toldTicks = ticks;
        Log("sim tick: %d ticks (%d of them late, more than one step), %d draw-only iterations, %d frames of the game's own; cameras %d, blends %d; models kept %d, written %d, poses written %d",
            (int)ticks, (int)late, (int)draws, (int)natives, cameraCount, (int)blended, (int)modelsKept, (int)modelsMoved, (int)posesWritten);
        if (mask2 & 2147483648u)
            Log("sim tick: the camera blended as a camera %d times (%d left element by element)", (int)cameraArcs, (int)cameraArcsLeft);
        if (mask2 & 4096)
            Log("sim tick: the visual data blended for %d pictures (%d words in all)", (int)visualBlends, (int)visualWords);
        if (mask & 4096)
            Log("sim tick: effects: %d ticks gave them the rest of a step", (int)effectTicks);
        if (startsHeld > 0) {
            Log("sim tick: effect starts: %d passes between ticks left an asked-for effect to the next tick", (int)startsHeld);
            startsHeld = 0;
        }
        if (piecesMoved > 0 || skinnedAtTicks > 0 || skinnedInBetween > 0) {
            Log("sim tick: pieces of crates: %d matrices written for a picture's moment; skinned ones: their update ran %d times at ticks, %d in between, bones written %d times",
                (int)piecesMoved, (int)skinnedAtTicks, (int)skinnedInBetween, (int)skinnedWritten);
            piecesMoved = 0;
            skinnedAtTicks = skinnedInBetween = skinnedWritten = 0;
        }
        if (boltsAsked > 0) {
            Log("sim tick: bolts: %d matrices asked for, %d given for a picture's moment; %d steps over 100 not going on from the one before (put somewhere else)",
                (int)boltsAsked, (int)boltsMoved, (int)boltsPut);
            boltsAsked = boltsMoved = boltsPut = 0;
        }
        if (specialAsked[0] + specialAsked[1] + specialAsked[2] > 0) {
            Log("sim tick: vehicle bolts (ground, water vehicle, land vehicle): %d / %d / %d takes, %d / %d / %d given for a picture's moment",
                (int)specialAsked[0], (int)specialAsked[1], (int)specialAsked[2], (int)specialMoved[0], (int)specialMoved[1], (int)specialMoved[2]);
            for (int i = 0; i < 3; i++) specialAsked[i] = specialMoved[i] = 0;
        }
        if (ownBoltsTaken > 0) {
            Log("sim tick: bolts of their own matrix: %d taken, %d given for a picture's moment", (int)ownBoltsTaken, (int)ownBoltsMoved);
            ownBoltsTaken = ownBoltsMoved = 0;
        }
        if (shapesAsked > 0) {
            Log("sim tick: particles that are physics bodies: %d matrices asked for, %d given for a picture's moment", (int)shapesAsked, (int)shapesMoved);
            shapesAsked = shapesMoved = 0;
        }
        if (shakesApart > 0 || shakesNotAsRead > 0) {
            Log("sim tick: camera shake: kept apart from the camera's own movement in %d ticks, not as read in %d", (int)shakesApart, (int)shakesNotAsRead);
            shakesApart = shakesNotAsRead = 0;
        }
        if (cutsByTurn > 0) {
            Log("sim tick: cameras: %d ticks blended that the view's position part alone would have called a cut (a turn far from the origin)", (int)cutsByTurn);
            cutsByTurn = 0;
        }
        if (wavesAtTicks > 0 || wavesInBetween > 0) {
            Log("sim tick: waves of the sea: their time taken on %d times at ticks, %d times in between", (int)wavesAtTicks, (int)wavesInBetween);
            wavesAtTicks = wavesInBetween = 0;
        }
        if (waterGatesShut > 0 || waterGatesOpen > 0) {
            Log("sim tick: the water's passes: run %d times in tick pictures, left out %d times in pictures in between", (int)waterGatesOpen, (int)waterGatesShut);
            waterGatesShut = waterGatesOpen = 0;
        }
        if (boxSheetCalls > 0) {
            AcquireSRWLockExclusive(&boxSheetLock);
            Log("sim tick: box light sheets: %d updates in %d pictures given %.2f s in all (the clock's game dt there: %.4f s)",
                (int)boxSheetCalls, (int)boxSheetPictures, boxSheetGiven, boxSheetGameDt);
            boxSheetCalls = boxSheetPictures = 0;
            boxSheetGiven = 0.0;
            ReleaseSRWLockExclusive(&boxSheetLock);
        }
        if (windsAtTicks > 0 || windsInBetween > 0) {
            Log("sim tick: wind: taken on %d times at ticks, %d times in between", (int)windsAtTicks, (int)windsInBetween);
            windsAtTicks = windsInBetween = 0;
        }
        if (tickLags > 0) {
            Log("sim tick: a tick's own picture: its first model was drawn %.2f ms after the tick began, on average of %d", tickLagSum / 8.192 / tickLags, (int)tickLags);
            tickLagSum = 0;
            tickLags = 0;
        }
        if (camerasLent > 0) {
            Log("sim tick: the effects' second phase saw the tick's picture's camera at %d ticks; at the draw the game's camera "
                "was as kept %d times, had moved since %d times", (int)camerasLent, (int)lentSame, (int)lentMoved);
            camerasLent = lentSame = lentMoved = 0;
        }
        if (movedBetweenPhases > 0) {
            Log("sim tick: the game's camera moved between a tick's two effects phases at %d ticks", (int)movedBetweenPhases);
            movedBetweenPhases = 0;
        }
        if ((mask & 1048576) && phase2Ticks > 0) {
            Log("sim tick: effects' second phase%s: %d ticks, a tick gave it %.2f ms and the pictures after it %.2f ms on average",
                (mask2 & 16) ? " (whole units)" : "", (int)phase2Ticks, phase2AtTicks / 8.192 / phase2Ticks, phase2InBetween / 8.192 / phase2Ticks);
            phase2AtTicks = phase2InBetween = 0;
            phase2Ticks = 0;
        }
        if (loosePosesKept > 0) {
            Log("sim tick: animated models that are not an entity's own: bones kept %d times at ticks, written %d times for a picture's moment, %d times not (the model had ended); put somewhere else (the tick's own bones stood): %d times such a model, %d times an entity's",
                (int)loosePosesKept, (int)loosePosed, (int)loosePosesGone, (int)loosePosesCut, (int)entityPosesCut);
            loosePosed = loosePosesKept = loosePosesGone = loosePosesCut = entityPosesCut = 0;
        }
        if (moviesAgain > 0) {
            Log("sim tick: movies: handed to the draw again in %d pictures between ticks", (int)moviesAgain);
            moviesAgain = 0;
        }
        if (posesTurnedAround > 0) {
            Log("sim tick: bones: %d steps of a model with %d or more skin matrices turned more than a quarter turn: cuts, not blended", (int)posesTurnedAround, kTurnCut);
            posesTurnedAround = 0;
        }
        if (partsShown > 0 || partsTurned > 0) {
            Log("sim tick: bones: the tick's own, not blended, in matrices of pictures: %d shown or hidden (ten times in size), %d turned more than a quarter turn",
                (int)partsShown, (int)partsTurned);
            partsShown = partsTurned = 0;
        }
        if (firstUpdates > 0 || everyCall > 0) {
            Log("sim tick: effects: %d new instances had a whole step as their first update; %d more were of an effect made anew in every call",
                (int)firstUpdates, (int)everyCall);
            firstUpdates = everyCall = 0;
        }
    }
    serial++;
    HudSheets::Frame(((mask2 & 2) ? 1u : 0u) | ((mask2 & 8) ? 2u : 0u));    // (hud_sheets.h: sheets of drawn pictures with pictures in between: the fruit's, the crate's)
    CausticSheet::Frame((mask2 & 16777216) != 0);           // (caustic_sheet.h: the sea-floor caustics' sheet with pictures in between)
    BYTE* clock = *(BYTE**)(Exe::AtZ(base, 0x1a61888));
    BYTE* render = *(BYTE**)(Exe::AtZ(base, 0x1a6d5c0));
    LONG cap = InterlockedCompareExchange(&g_effectiveFpsCap, 0, 0);
    double capExact = (double)cap;
    static UINT32 lastEntry = 0;
    UINT32 entry = GameTime();
    float sinceEntry = (float)(UINT32)(entry - lastEntry) / 8192.0f;   // the time the iteration before took
    lastEntry = entry;
    // Rolling average frame time used solely as a guard when honoring RTSS profile limits (prevents applying a
    // configured 1/cap step if RTSS is not actively limiting the process).
    static double frameAverage = 0.0;
    static LONG loadSeenStarts = 0;                         // tracks map starts for fixed-step loading
    static bool loadPending = false;
    static int tickSettle = 0, tickSettleTicks = 0;         // post-load settle counter on the 60 Hz tick path
    if (sinceEntry > 0.0f && sinceEntry < 0.25f)
        frameAverage = frameAverage == 0.0 ? sinceEntry : frameAverage * 0.8 + sinceEntry * 0.2;
    bool capFromRtss = false;
    if (mask2 & 4194304) {                                  // adopt active RTSS profile cap when frame rate matches it
        LONG rtss = InterlockedCompareExchange(&g_rtssCapX100, 0, 0);
        if (rtss > 0 && (cap <= 0 || rtss < cap * 100) && frameAverage >= 0.95 * 100.0 / (double)rtss) {
            capExact = (double)rtss / 100.0;
            cap = (LONG)floor(capExact + 0.5);
            capFromRtss = true;
        }
    }
    InterlockedExchange(&g_rtssAppliedCap, capFromRtss ? cap : 0);
    static bool front = false;
    static char toldPath[96] = { 1, 0 };
    bool frontNow = FrontEnd();
    SoundCallback::frontEnd = frontNow;                     // (sound_callback.h: the front end's sounds keep FMOD's timing)
    InterlockedExchange(&g_frontEndNow, frontNow ? 1 : 0);  // (dxgi_proxy.cpp: the version line, start screen only)
    if (frontNow != front || strcmp(toldPath, levelPath) != 0) {
        front = frontNow;
        strcpy_s(toldPath, levelPath);
        Log("sim tick: level \"%s\": %s", levelPath, front ? "the front end, the game's own frames" : "on ticks");
    }
    // Anchor the integer-unit step pattern (e.g., 273/274 at 30 FPS) to the first unpaused frame after each map
    // start or level change (or cap change) so fractional rounding lands on the same level frames every run.
    // The 60 Hz tick path above 60 FPS counts its 136/137 cadence with this same counter.
    static INT64 evenPattern = 0;
    static LONG patternCap = 0, patternStarts = 0;
    static double evenFrac = 0.0;                           // the part of a clock unit the even steps carry on
    static bool patternLive = false;
    static char patternPath[96] = { 1, 0 };
    if (SoundFreeze::mapStarts != patternStarts || strcmp(patternPath, levelPath) != 0) {
        patternStarts = SoundFreeze::mapStarts;
        strcpy_s(patternPath, levelPath);
        patternLive = false;
    }
    if (!patternLive && clock && clock[0x2c] == 0) {
        patternLive = true;
        evenPattern = 0;
        patternCap = cap;
        evenFrac = 0.0;
    }
    // Run the first gameplay frame after a load through the fixed-step loading branch even above 60 FPS so the
    // initial update sequence matches the 60 FPS cap path identically.
    bool loadAsOwn = loadPending && (mask2 & 4194304) && SoundFreeze::mapStarts == loadSeenStarts;
    if (!on || !clock || !render || (cap > 0 && cap <= 60) || UncappedPhysicsActive(cap) || clock[0x2c] != 0 ||
        *(float*)(clock + 0x38) != 0.0f || front || loadAsOwn) {
        if (gated) {
            RestoreCameras();
            RestoreVisual();
            RestorePoses();
            RestoreWaves();
            RestoreOwnBolts();
            memset(wavePools, 0, sizeof(wavePools));
            cameraCount = 0;
        }
        gated = false;
        natives++;
        if (clock && clock[0x2c] == 0 && UncappedPhysicsActive(cap)) uncappedRan = true;   // (see the tick's start)
        stageNowKnown = false;                              // native frames use the game's own dt (ModelDtAt)
        if (modelDtUse) *modelDtUse = 0;
        // Update paused game dt (mask 2097152): while paused (clock+0x2c != 0), CClock leaves clock+0x28 frozen at
        // the last pre-pause step, causing pause-menu VFX (which read +0x28) to run at the wrong speed at high FPS or
        // after switching caps while paused. Writing the real elapsed frame time (clamped to <= 1/20 s so 30 FPS
        // frames pass) keeps pause-menu VFX at real time without affecting simulation.
        if (on && clock && (mask & 2097152) && clock[0x2c] != 0 && sinceEntry > 0.0f && sinceEntry <= 1.0f / 20.0f)
            *(float*)(clock + 0x28) = sinceEntry;
        movieCount = 0;                                     // clear cached movies on native frames
        static LONG evenCap = 0;
        static double evenDue = 0.0;                        // the clock units given since the anchor (held to real time)
        static UINT32 evenStart = 0, evenLastT = 0;
        static bool evenRunning = false;
        static LONG evenMapStarts = 0;
        static int evenSettle = 0, evenSettleFrames = 0;
        static bool evenByBeat = false;
        {   // Fixed-step loading (mask2 bit 22): from each map start (SoundFreeze::mapStarts) through the first
            // unpaused gameplay frame, drive clock+0x28 and clock+0x38 with deterministic whole-unit 1/cap steps
            // (or 1/60 s when running on 60 Hz ticks) so load-time frame jitter does not vary initial spawn state.
            LONG startsNow = SoundFreeze::mapStarts;
            if (startsNow != loadSeenStarts) {
                loadSeenStarts = startsNow;
                loadPending = true;
            }
            // Not in the front end: it has no gameplay to keep the same and runs on the game's own frames (a level chosen
            // there leaves the front end before its map starts, so its load frames still come here).
            bool loadEven = cap >= 20 && cap <= 60, loadTicks = cap <= 0 || cap > 60;
            if (loadPending && !front && on && clock && (mask2 & 4194304) && (loadEven || loadTicks) &&
                *(float*)(clock + 0x38) == 0.0f && (!capFromRtss || frameAverage >= 0.95 / capExact)) {
                if (loadTicks) InterlockedExchange(&loadHoldSerial, (LONG)serial);   // (loads above 60 held at 60 FPS)
                bool gameplay = clock[0x2c] == 0 && !front;
                float t = (float)(floor(8192.0 / (loadEven ? capExact : 60.0) + 1e-6) / 8192.0);
                // Gameplay load frames take the pattern's own step (the tick's step above 60), so the frames after the load
                // continue the same cadence at every cap.
                if (patternLive && clock[0x2c] == 0 && cap == patternCap) {
                    double unit = loadEven ? 8192.0 / capExact : kStep;
                    const double upTo = floor((double)(evenPattern + 1) * unit + 1e-6);
                    t = (float)((upTo - floor((double)evenPattern * unit + 1e-6)) / 8192.0);
                    evenPattern++;
                    evenFrac = (double)evenPattern * unit - upTo;   // (the even steps go on from here)
                }
                *(float*)(clock + 0x28) = t;
                *(float*)(clock + 0x38) = t;
                *(UINT32*)(clock + 0x10) = GameTime();
                keepRunning = realFrame(client);
                if (*(float*)(clock + 0x38) == t) *(float*)(clock + 0x38) = 0.0f;
                if (gameplay) loadPending = false;
                evenRunning = false;
                return keepRunning;
            }
            if (!on || !(mask2 & 4194304) || (cap > 0 && cap < 20)) loadPending = false;   // (off, or a cap below 20: not ours)
        }
        // Even steps at 20..60 FPS caps (mask2 bit 22):
        // Supplies exact 1/cap integer clock-unit steps through clock+0x38 (accumulating k * 8192 / cap), locked to
        // wall-clock GameTime (adding catch-up steps up to 0.1 s if behind, holding 1 unit if >0.9 step ahead, and
        // resynchronizing on >8-step hitches). After each load, restart, unpause, or cap change, each frame receives
        // strictly 1 step while re-anchoring to real time until kEvenSettle (10) consecutive frames arrive within
        // 0.5..1.5 steps (or 2 s elapse), preventing post-load OS stutter from shifting spawn physics.
        // While the monitor paces the pictures (PictureUnits, dxgi_proxy.cpp), a step is one picture's time on the screen
        // (n refreshes of this monitor as measured, followed as the measurement improves; a lean of at most 0.05 clock
        // units a step toward real time keeps a hair of error from ever adding up): the game keeps real time and every picture
        // moves on by the same step, where 1/cap steps fell behind a 59.95 Hz monitor's pictures and caught up with a
        // double step every ~20 s.
        const int kEvenSettle = 10;
        if (on && clock && (mask2 & 4194304) && cap >= 20 && cap <= 60 && clock[0x2c] == 0 &&
            *(float*)(clock + 0x38) == 0.0f && !front && (!capFromRtss || frameAverage >= 0.95 / capExact)) {
            UINT32 nowT = GameTime();
            const double capUnit = 8192.0 / capExact;
            double beatUnit = capFromRtss ? 0.0 : PictureUnits();
            if (fabs(beatUnit - capUnit) > 0.01 * capUnit) beatUnit = 0.0;   // (not this cap's rhythm)
            const bool byBeat = beatUnit > 0.0;
            LONG starts = SoundFreeze::mapStarts;
            if (byBeat != evenByBeat) {
                static int toldUnit = 0;
                if (toldUnit < 20) {
                    toldUnit++;
                    Log(byBeat ? "even steps: a picture's time on the screen, %.3f units (the monitor paces the pictures)"
                               : "even steps: 1/cap, %.3f units", byBeat ? beatUnit : capUnit);
                }
                evenByBeat = byBeat;
            }
            const double unit = byBeat ? beatUnit : capUnit;   // (evenDue keeps what was given: the step may change)
            const bool anew = !evenRunning || cap != evenCap || starts != evenMapStarts;
            if (anew) {
                evenRunning = true;
                evenCap = cap;
                evenMapStarts = starts;
                evenDue = 0.0;
                evenStart = nowT;
                evenSettle = kEvenSettle;
                evenSettleFrames = 0;
            } else if (evenSettle > 0) {
                double frameReal = (double)(UINT32)(nowT - evenLastT);
                evenSettle = frameReal >= 0.5 * unit && frameReal <= 1.5 * unit ? evenSettle - 1 : kEvenSettle;
                if (++evenSettleFrames >= 2 * cap) evenSettle = 0;
                evenStart = nowT - (UINT32)floor(evenDue + 1e-6);   // re-anchored: this frame one step
            }
            evenLastT = nowT;
            double real = (double)(UINT32)(nowT - evenStart);
            double ahead = real - evenDue;
            int most = (int)floor(0.1 * capExact + 1e-6);          // (the physics takes at most 0.1 s a frame)
            if (most < 1) most = 1;
            // (0.9 / 1.9: a frame late by one whole step must not leave 0.99999 of it behind by rounding)
            int give = ahead >= 1.9 * unit ? 3 : (ahead >= 0.9 * unit ? 2 : (ahead <= -0.9 * unit ? 0 : 1));
            // (0: the game is 0.9 step AHEAD of real time, frames a little faster than the cap: this frame holds, one
            // clock unit, so the game never runs fast; locked both ways)
            bool fresh = false;
            if (ahead > 8.0 * unit || ahead < -2.0 * unit) {          // a hitch or a jump in the clock: anew; a hitch's
                give = ahead > 0.0 ? 1000 : 1;                        // frame takes the most (0.1 s), as the game's own
                evenDue = 0.0;                                        // clamp gives a long frame, and counts as one
                evenStart = nowT;                                     // step of the new count
                fresh = true;
            }
            if (give > most) give = most;
            if (cap != patternCap) {
                patternCap = cap;
                evenPattern = 0;
                evenFrac = 0.0;
            }
            double lean = 0.0;                                       // (while the monitor paces, settled, in step)
            if (byBeat && evenSettle == 0 && give == 1 && !fresh && fabs(ahead) < 0.5 * unit) {
                lean = ahead * 0.005;
                if (lean > 0.05) lean = 0.05;
                if (lean < -0.05) lean = -0.05;
            }
            const double sum = evenFrac + (double)give * (unit + lean);
            const double given = floor(sum + 1e-6);                  // (whole clock units: 136 or 137 at 60)
            evenFrac = sum - given;
            evenDue += fresh ? unit : given;
            evenPattern += give;
            float fixedEven = (float)((given >= 1.0 ? given : 1.0) / 8192.0);   // (a hold: one unit, 0 would be
                                                                                 // "no fixed step")
            *(float*)(clock + 0x38) = fixedEven;
            *(UINT32*)(clock + 0x10) = nowT;                          // (the clock's own stamp goes on from here)
            keepRunning = realFrame(client);
            if (*(float*)(clock + 0x38) == fixedEven) *(float*)(clock + 0x38) = 0.0f;
            return keepRunning;
        }
        evenRunning = false;
        return keepRunning = realFrame(client);
    }
    UINT32 now = GameTime();
    INT64 step = (INT64)floor((double)now / kStep);
    if (!gated) {                                           // the first tick comes at the next boundary
        gated = true;
        lastStep = step;
        stepTime = (double)step * kStep;
        // Reset all sub-step time accumulators when (re-)entering tick gating so elapsed pause/loading time
        // cannot dump a large accumulated delta into VFX phase 2 or box-light sheets on the first resumed frame.
        effectsTime = guiTime = phase2Time = phase2Real = boxSheetTime = (double)now;
        tickSettle = 10;                                    // post-load single-step settle period (see below)
        tickSettleTicks = 0;
    }
    loadPending = false;                                    // gameplay on ticks ends any pending load
    loadSeenStarts = SoundFreeze::mapStarts;
    RestoreOwnBolts();                                      // restore self-matrix bolts before CVfxBolt::update reads them
    if (step <= lastStep) {
        boxSheetIteration++;                                // new rendered frame for BoxSheetAdvance
        Draw(clock, render);
        if (modelDtUse) *modelDtUse = 0;
        return keepRunning;
    }
    // Post-load settle on the 60 Hz tick path (mask2 bit 22): drop missed steps until 10 consecutive ticks arrive
    // on time (capped at 120 ticks = 2 s) so post-load stutter does not produce multi-step catch-up updates.
    if (tickSettle > 0) {
        if (mask2 & 4194304) {
            INT64 behind = step - lastStep;
            tickSettle = behind == 1 ? tickSettle - 1 : 10;
            if (++tickSettleTicks >= 120) tickSettle = 0;
            if (behind > 1) lastStep = step - 1;
        } else {
            tickSettle = 0;
        }
    }
    float fixed = (float)((floor((double)step * kStep + 1e-6) - floor((double)lastStep * kStep + 1e-6)) / 8192.0);
    // Count the 136/137-unit cadence with the level-anchored counter (evenPattern) rather than the absolute clock grid,
    // continuing through pauses exactly as a 60 FPS cap does, so updates above 60 FPS take the same integer-unit steps as
    // 60 FPS while rendering still uses stepTime. A pattern counted in another cap's step (20..59) restarts.
    if (mask2 & 4194304) {
        INT64 n = step - lastStep;
        if (patternCap > 0 && patternCap < 60) {
            patternCap = cap;
            evenPattern = 0;
        }
        fixed = (float)((floor((double)(evenPattern + n) * kStep + 1e-6) - floor((double)evenPattern * kStep + 1e-6)) / 8192.0);
        evenPattern += n;
    }
    if (step - lastStep > 1) late++;
    lastStep = step;
    stepTime = (double)step * kStep;
    ticks++;
    *(float*)(clock + 0x38) = fixed;
    *(UINT32*)(clock + 0x10) = now;                         // the clock's own stamp, so that its own time goes on from here
    RestoreCameras();
    RestoreVisual();
    RestorePoses();
    RestoreWaves();
    RestoreOwnBolts();
    // After Uncapped Physics ran the game on the native path, every state kept from the last tick is from before
    // that stretch: skip a number so nothing blends from it (pauses, loads and caps of 60 or below are untouched).
    if (uncappedRan) { tickNumber += 2; uncappedRan = false; }
    tickNumber++;
    double moment = TickMoment(now);
    tickEntry = (double)now;
    phase2Moment = moment;
    double effectsTo = mask & 4194304 ? moment : stepTime, guiTo = mask & 16777216 ? moment : stepTime;
    boxSheetTickTo = effectsTo;                             // (the box lights' sheets go up to where the effects go:
    boxSheetIteration++;                                    // see BoxSheetAdvance)
    effectsStep = -1.0f;
    if (mask & 4096) {                                      // the effects get what the pictures since the last tick left of this step
        double left = effectsTo - effectsTime;
        if (left >= 0.0 && left <= 2.0 * kStep) {
            left = Whole(left);                             // (the rest stays for the next call: see Whole)
            effectsStep = (float)(left / 8192.0);
            effectsTo = effectsTime + left;
            effectTicks++;
        }
    }
    effectsTime = effectsTo;
    guiStep = -1.0f;
    if ((mask & 32768) && guiTimed) {                       // the GUI likewise
        double left = guiTo - guiTime;
        if (left >= 0.0 && left <= 2.0 * kStep) guiStep = (float)(left / 8192.0);
    }
    guiTime = guiTo;
    movieCount = 0;                                         // (see MoviesAgain)
    tickFadeDt = fixed;                                     // (the fades take the tick's step: see StepFadeUpdate)
    keepRunning = realFrame(client);
    tickFadeDt = -1.0f;
    if (modelDtUse) *modelDtUse = 0;                       // (set by TickStage0 for this frame's model calls)
    effectsStep = -1.0f;
    guiStep = -1.0f;
    if (*(float*)(clock + 0x38) == fixed) *(float*)(clock + 0x38) = 0.0f;   // (else the engine set its own in that frame)
    if (camerasOf != tickNumber) KeepCameras();             // (no model was drawn in that frame)
    return keepRunning;
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    strcpy_s(flagPath, g_logPath);
    char* slash = strrchr(flagPath, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flagPath, "simtick60.on");
    if (GetFileAttributesA(flagPath) == INVALID_FILE_ATTRIBUTES) return;
    //   27c9b: call 28130 | 27ca0: mov rcx,rax | 27ca3: call 169b90 | 27ca8: test al,al
    static const BYTE expected[15] = { 0xe8,0x90,0x04,0x00,0x00, 0x48,0x8b,0xc8, 0xe8,0xe8,0x1e,0x14,0x00, 0x84,0xc0 };
    // The draw stage calls inside exe+0x169b90: call site, target.
    static const UINT32 stages[5][2] = { { 0x16a3ca, 0x30e5d0 }, { 0x16a3d2, 0x30f3e0 }, { 0x16a3e6, 0x308980 },
                                         { 0x16a3ee, 0x30dc20 }, { 0x16a413, 0x31e680 } };
    // (Xbox build: the same five instructions at exe+0x2ab9b with its own call distances: checked by what the calls
    // reach, through the address table, and the bytes between them)
    const BYTE* loop = Exe::AtZ(base, 0x27c9b);
    bool match = Exe::steam ? memcmp(loop, expected, sizeof(expected)) == 0
                            : Exe::Calls(base, 0x27c9b, 0x28130) && memcmp(loop + 5, expected + 5, 3) == 0 &&
                              Exe::Calls(base, 0x27ca3, 0x169b90) && loop + 8 == Exe::AtZ(base, 0x27ca3) &&
                              memcmp(loop + 13, expected + 13, 2) == 0;
    for (int i = 0; i < 5 && match; i++)
        match = Exe::Calls(base, stages[i][0], stages[i][1]);
    if (!match) {
        Log("sim tick: guard failed, not installed");
        return;
    }
    BYTE* site = Exe::AtZ(base, 0x27ca3);
    BYTE* stub = nullptr;
    for (INT64 delta = 0x1000000; delta < 0x70000000 && !stub; delta += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    INT64 distance = stub ? (INT64)(stub - (site + 5)) : 0;
    if (!stub || distance > 0x7fffffffLL || distance < -0x7fffffffLL - 1) {
        Log("sim tick: no stub near the exe, not installed");
        return;
    }
    stub[0] = 0x48; stub[1] = 0xB8;                     // mov rax, Frame ; jmp rax
    *(UINT64*)(stub + 2) = (UINT64)&Frame;
    stub[10] = 0xFF; stub[11] = 0xE0;
    realFrame = (FrameFn)(Exe::AtZ(base, 0x169b90));
    FlushInstructionCache(GetCurrentProcess(), stub, 12);
    DWORD old = 0, discarded = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        Log("sim tick: code protection failed, not installed");
        return;
    }
    *(INT32*)(site + 1) = (INT32)distance;
    VirtualProtect(site, 5, old, &discarded);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    on = true;
    Log("sim tick: installed; above 60 FPS the game simulates on 60 Hz ticks and only draws in between");
    //   2073ba: call 4c6d90 (draw stage 0: an entity's matrix to its model)
    static const BYTE expectedModel[5] = { 0xe8,0xd1,0xf9,0x2b,0x00 };
    BYTE* modelSite = Exe::AtZ(base, 0x2073ba);
    BYTE* modelStub = stub + 0x20;
    INT64 modelDistance = (INT64)(modelStub - (modelSite + 5));
    // (Xbox build: the same call at exe+0x23444a, in draw stage 0 itself, where exe+0x207310's code is inlined)
    if ((Exe::steam ? memcmp(modelSite, expectedModel, 5) != 0 : !Exe::Calls(base, 0x2073ba, 0x4c6d90)) ||
        modelDistance > 0x7fffffffLL || modelDistance < -0x7fffffffLL - 1 ||
        !VirtualProtect(modelSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        Log("sim tick: model guard failed; entity models stay at their tick positions");
        return;
    }
    modelStub[0] = 0x48; modelStub[1] = 0xB8;           // mov rax, EntityModel ; jmp rax
    *(UINT64*)(modelStub + 2) = (UINT64)&EntityModel;
    modelStub[10] = 0xFF; modelStub[11] = 0xE0;
    realEntityModel = (EntityModelFn)(Exe::AtZ(base, 0x4c6d90));
    FlushInstructionCache(GetCurrentProcess(), modelStub, 12);
    *(INT32*)(modelSite + 1) = (INT32)modelDistance;
    VirtualProtect(modelSite, 5, old, &discarded);
    FlushInstructionCache(GetCurrentProcess(), modelSite, 5);
    Log("sim tick: entity models and their bones can be drawn for the moment of each picture (masks 512, 1024)");
    //   Steam: 157f06, 16f741: call 157e30 (a model asks for its bones to be worked out: see AnimRequest; 3 args).
    //   Xbox: 0x157e30 is inlined into 0x149d60 (= Steam 0x157ed0, 2 args), called from 5 sites: 0x1622b4 (= Steam
    //   0x16f741) and 0x6d3f41 / 0x6d3f6c / 0x6d3f80 / 0x6d406f in 0x6d3ea0 (= Steam 0x6f35b0): see XboxAnimRequest.
    static const UINT32 requestSites[2] = { 0x157f06, 0x16f741 };
    BYTE* requestStub = stub + 0x1e0;
    if (Exe::steam) {
        requestStub[0] = 0x48; requestStub[1] = 0xB8;       // mov rax, AnimRequest ; jmp rax
        *(UINT64*)(requestStub + 2) = (UINT64)&AnimRequest;
        requestStub[10] = 0xFF; requestStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), requestStub, 12);
        if (Exe::Calls(base, requestSites[0], 0x157e30) && Exe::Calls(base, requestSites[1], 0x157e30)) {
            realAnimRequest = (AnimRequestFn)(Exe::AtZ(base, 0x157e30));
            for (int i = 0; i < 2; i++) {
                BYTE* requestAt = Exe::AtZ(base, requestSites[i]);
                INT64 requestDistance = (INT64)(requestStub - (requestAt + 5));
                if (requestDistance > 0x7fffffffLL || requestDistance < -0x7fffffffLL - 1 || !VirtualProtect(requestAt, 5, PAGE_EXECUTE_READWRITE, &old)) continue;
                *(INT32*)(requestAt + 1) = (INT32)requestDistance;
                VirtualProtect(requestAt, 5, old, &discarded);
                FlushInstructionCache(GetCurrentProcess(), requestAt, 5);
            }
            Log("sim tick: the bones of animated models that are not an entity's own can be drawn for the moment of each picture (mask2 128)");
        } else {
            Log("sim tick: animation request guard failed (mask2 128 leaves those models' bones standing between ticks)");
        }
    } else if (Exe::xbox) {
        static const UINT32 xReqSites[5] = { 0x1622b4, 0x6d3f41, 0x6d3f6c, 0x6d3f80, 0x6d406f };
        static const BYTE xReqHead[15] = { 0x48,0x89,0x5c,0x24,0x10, 0x48,0x89,0x6c,0x24,0x18, 0x56, 0x48,0x83,0xec,0x20 };
        UINT32 xFn = Exe::Rva(0x157ed0);
        bool xReqOk = xFn && memcmp(base + xFn, xReqHead, sizeof(xReqHead)) == 0;
        for (int i = 0; i < 5 && xReqOk; i++) {
            BYTE* at = base + xReqSites[i];
            xReqOk = at[0] == 0xe8 && *(INT32*)(at + 1) == (INT32)(xFn - (xReqSites[i] + 5));
        }
        if (xReqOk) {
            requestStub[0] = 0x48; requestStub[1] = 0xB8;   // mov rax, XboxAnimRequest ; jmp rax
            *(UINT64*)(requestStub + 2) = (UINT64)&XboxAnimRequest;
            requestStub[10] = 0xFF; requestStub[11] = 0xE0;
            FlushInstructionCache(GetCurrentProcess(), requestStub, 12);
            realXboxAnimRequest = (XboxAnimRequestFn)(base + xFn);
            for (int i = 0; i < 5; i++) {
                BYTE* requestAt = base + xReqSites[i];
                INT64 requestDistance = (INT64)(requestStub - (requestAt + 5));
                if (requestDistance > 0x7fffffffLL || requestDistance < -0x7fffffffLL - 1 || !VirtualProtect(requestAt, 5, PAGE_EXECUTE_READWRITE, &old)) continue;
                *(INT32*)(requestAt + 1) = (INT32)requestDistance;
                VirtualProtect(requestAt, 5, old, &discarded);
                FlushInstructionCache(GetCurrentProcess(), requestAt, 5);
            }
            Log("sim tick: the bones of animated models that are not an entity's own can be drawn for the moment of each picture (mask2 128)");
        } else {
            Log("sim tick: animation request guard failed (mask2 128 leaves those models' bones standing between ticks)");
        }
    }
    //   16a1fc: mov rax,[rcx] | 16a1ff: call [rax+0xb0] (the gameplay block's CGuiManager::update, rcx = the manager)
    BYTE expectedGui[9] = { 0x48,0x8b,0x01, 0xff,0x90,0xb0,0x00,0x00,0x00 };
    *(UINT32*)(expectedGui + 5) = Exe::Slot(0xb0);         // (Xbox build: call [rax+0xc8], the engine's slots shifted)
    BYTE* guiSite = Exe::AtZ(base, 0x16a1ff);
    BYTE* guiStub = stub + 0x80;
    INT64 guiDistance = (INT64)(guiStub - (guiSite + 5));
    if (memcmp(guiSite - 3, expectedGui, 9) == 0 && guiDistance <= 0x7fffffffLL && guiDistance >= -0x7fffffffLL - 1 &&
        VirtualProtect(guiSite, 6, PAGE_EXECUTE_READWRITE, &old)) {
        guiStub[0] = 0x48; guiStub[1] = 0xB8;           // mov rax, TickGui ; jmp rax
        *(UINT64*)(guiStub + 2) = (UINT64)&TickGui;
        guiStub[10] = 0xFF; guiStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), guiStub, 12);
        guiSite[0] = 0xe8;                              // call TickGui ; nop
        *(INT32*)(guiSite + 1) = (INT32)guiDistance;
        guiSite[5] = 0x90;
        VirtualProtect(guiSite, 6, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), guiSite, 6);
        guiTimed = true;
        Log("sim tick: the GUI can be given the time of each picture (mask 32768)");
    } else {
        Log("sim tick: GUI guard failed; the GUI keeps standing still between ticks (mask 32768 does nothing)");
    }
    //   16d177: mov rcx,[rsi+0xa8] | 16d17e: xor r8d,r8d | 16d181: movaps xmm1,xmm6 | 16d184: call 16c740 (inside
    //   CGuiManager::update: the fade manager's update; see StepFadeUpdate)
    {
        char fadeFlag[MAX_PATH];
        strcpy_s(fadeFlag, g_logPath);
        char* fadeSlash = strrchr(fadeFlag, '\\');
        if (fadeSlash) *(fadeSlash + 1) = 0;
        strcat_s(fadeFlag, "fadestep.on");
        BYTE fadeSetup[13] = { 0x48,0x8b,0x8e,0xa8,0x00,0x00,0x00, 0x45,0x33,0xc0, 0x0f,0x28,0xce };
        if (Exe::xbox) fadeSetup[2] = 0x8f;                 // (Xbox build: mov rcx,[rdi+0xa8], the rest the same)
        BYTE* fadeSite = Exe::AtZ(base, 0x16d184);
        BYTE* fadeStub = stub + 0x320;
        INT64 fadeDistance = (INT64)(fadeStub - (fadeSite + 5));
        if (GetFileAttributesA(fadeFlag) == INVALID_FILE_ATTRIBUTES) {
            Log("sim tick: fadestep.on not present: the fades keep each picture's time above 60");
        } else if (memcmp(Exe::AtZ(base, 0x16d177), fadeSetup, sizeof(fadeSetup)) == 0 && Exe::Calls(base, 0x16d184, 0x16c740) &&
                   fadeDistance <= 0x7fffffffLL && fadeDistance >= -0x7fffffffLL - 1 &&
                   VirtualProtect(fadeSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
            realFadeUpdate = (FadeUpdateFn)(Exe::AtZ(base, 0x16c740));
            fadeStub[0] = 0x48; fadeStub[1] = 0xB8;         // mov rax, StepFadeUpdate ; jmp rax
            *(UINT64*)(fadeStub + 2) = (UINT64)&StepFadeUpdate;
            fadeStub[10] = 0xFF; fadeStub[11] = 0xE0;
            FlushInstructionCache(GetCurrentProcess(), fadeStub, 12);
            *(INT32*)(fadeSite + 1) = (INT32)fadeDistance;
            VirtualProtect(fadeSite, 5, old, &discarded);
            FlushInstructionCache(GetCurrentProcess(), fadeSite, 5);
            Log("sim tick: the screen fades move on the game's steps above 60 (vehicles' start)");
        } else {
            Log("sim tick: fade guard failed (screen fades stay per-frame above 60)");
        }
    }
    //   aa562f: call ab1670 (the effects' update: the timed emitters of this phase)
    static const BYTE expectedEmitters[5] = { 0xe8,0x3c,0xc0,0x00,0x00 };
    BYTE* emittersSite = Exe::AtZ(base, 0xaa562f);
    BYTE* emittersStub = stub + 0xa0;
    INT64 emittersDistance = (INT64)(emittersStub - (emittersSite + 5));
    if ((Exe::steam ? memcmp(emittersSite, expectedEmitters, 5) == 0 : Exe::Calls(base, 0xaa562f, 0xab1670)) &&
        emittersDistance <= 0x7fffffffLL && emittersDistance >= -0x7fffffffLL - 1 &&
        VirtualProtect(emittersSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        emittersStub[0] = 0x48; emittersStub[1] = 0xB8; // mov rax, Emitters ; jmp rax
        *(UINT64*)(emittersStub + 2) = (UINT64)&Emitters;
        emittersStub[10] = 0xFF; emittersStub[11] = 0xE0;
        realEmitters = (EmittersFn)(Exe::AtZ(base, 0xab1670));
        FlushInstructionCache(GetCurrentProcess(), emittersStub, 12);
        *(INT32*)(emittersSite + 1) = (INT32)emittersDistance;
        VirtualProtect(emittersSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), emittersSite, 5);
        Log("sim tick: the effects' timed emitters can be kept to the ticks (mask 524288)");
    } else {
        Log("sim tick: emitters guard failed (mask 524288 does nothing)");
    }
    //   aa5623 / aafac5: call aad2a0 (the effects' update: start the effects asked for); aafad1: call ab1670 after it
    {
        static const UINT32 startSites[2] = { 0xaa5623, 0xaafac5 };
        BYTE* startsStub = stub + 0x340;
        BYTE* midStub = stub + 0x360;
        BYTE* midSite = Exe::AtZ(base, 0xaafad1);
        INT64 midDistance = (INT64)(midStub - (midSite + 5));
        bool ok = Exe::Calls(base, 0xaafad1, 0xab1670) && midDistance <= 0x7fffffffLL && midDistance >= -0x7fffffffLL - 1;
        for (int i = 0; i < 2 && ok; i++) {
            BYTE* site = Exe::AtZ(base, startSites[i]);
            INT64 distance = (INT64)(startsStub - (site + 5));
            ok = Exe::Calls(base, startSites[i], 0xaad2a0) && distance <= 0x7fffffffLL && distance >= -0x7fffffffLL - 1;
        }
        int patched = 0;
        if (ok) {
            startsStub[0] = 0x48; startsStub[1] = 0xB8;     // mov rax, Starts ; jmp rax
            *(UINT64*)(startsStub + 2) = (UINT64)&Starts;
            startsStub[10] = 0xFF; startsStub[11] = 0xE0;
            midStub[0] = 0x48; midStub[1] = 0xB8;           // mov rax, MidEmitters ; jmp rax
            *(UINT64*)(midStub + 2) = (UINT64)&MidEmitters;
            midStub[10] = 0xFF; midStub[11] = 0xE0;
            realStarts = (StartsFn)(Exe::AtZ(base, 0xaad2a0));
            realMidEmitters = (EmittersFn)(Exe::AtZ(base, 0xab1670));
            FlushInstructionCache(GetCurrentProcess(), startsStub, 12);
            FlushInstructionCache(GetCurrentProcess(), midStub, 12);
            // (the emitters after a start first: held only once all three are ours, see HoldStarts)
            BYTE* sites[3] = { midSite, Exe::AtZ(base, startSites[0]), Exe::AtZ(base, startSites[1]) };
            BYTE* stubs[3] = { midStub, startsStub, startsStub };
            for (int i = 0; i < 3 && patched == i; i++) {
                if (!VirtualProtect(sites[i], 5, PAGE_EXECUTE_READWRITE, &old)) break;
                *(INT32*)(sites[i] + 1) = (INT32)(INT64)(stubs[i] - (sites[i] + 5));
                VirtualProtect(sites[i], 5, old, &discarded);
                FlushInstructionCache(GetCurrentProcess(), sites[i], 5);
                patched++;
            }
        }
        startsHooked = patched == 3;
        if (startsHooked) Log("sim tick: effects asked for between ticks start on the next tick, as at 60 (mask2 524288)");
        else Log("sim tick: effect starts guard failed (%d of 3 sites; mask2 524288 does nothing)", patched);
    }
    //   aafa96: call aa5680 (the effects' update: one instance)
    BYTE* instanceSite = Exe::AtZ(base, 0xaafa96);
    BYTE* instanceStub = stub + 0x1c0;
    INT64 instanceDistance = (INT64)(instanceStub - (instanceSite + 5));
    if (Exe::Calls(base, 0xaafa96, 0xaa5680) &&
        instanceDistance <= 0x7fffffffLL && instanceDistance >= -0x7fffffffLL - 1 && VirtualProtect(instanceSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        instanceStub[0] = 0x48; instanceStub[1] = 0xB8; // mov rax, EffectInstance ; jmp rax
        *(UINT64*)(instanceStub + 2) = (UINT64)&EffectInstance;
        instanceStub[10] = 0xFF; instanceStub[11] = 0xE0;
        realInstance = (InstanceFn)(Exe::AtZ(base, 0xaa5680));
        FlushInstructionCache(GetCurrentProcess(), instanceStub, 12);
        *(INT32*)(instanceSite + 1) = (INT32)instanceDistance;
        VirtualProtect(instanceSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), instanceSite, 5);
        Log("sim tick: a new effect's first update can be a whole step (mask2 32)");
    } else {
        Log("sim tick: effect instance guard failed (mask2 32 does nothing)");
    }
    //   30f0f3: call 17a420 (CVfxDrawDebrisOperator's update: a piece's matrix to its model)
    BYTE* debrisSite = Exe::AtZ(base, 0x30f0f3);
    BYTE* debrisStub = stub + 0xe0;
    INT64 debrisDistance = (INT64)(debrisStub - (debrisSite + 5));
    if (Exe::Calls(base, 0x30f0f3, 0x17a420) &&
        debrisDistance <= 0x7fffffffLL && debrisDistance >= -0x7fffffffLL - 1 && VirtualProtect(debrisSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        debrisStub[0] = 0x48; debrisStub[1] = 0xB8;     // mov rax, DebrisModel ; jmp rax
        *(UINT64*)(debrisStub + 2) = (UINT64)&DebrisModel;
        debrisStub[10] = 0xFF; debrisStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), debrisStub, 12);
        *(INT32*)(debrisSite + 1) = (INT32)debrisDistance;
        VirtualProtect(debrisSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), debrisSite, 5);
        Log("sim tick: the pieces of a broken crate can be drawn for the moment of each picture (mask 134217728)");
    } else {
        Log("sim tick: debris guard failed (mask 134217728 does nothing)");
    }
    //   329dd4: call 4e01f0 (CVfxBolt's update: the bolt point's matrix)
    BYTE* boltSite = Exe::AtZ(base, 0x329dd4);
    BYTE* boltStub = stub + 0x120;
    INT64 boltDistance = (INT64)(boltStub - (boltSite + 5));
    if (Exe::Calls(base, 0x329dd4, 0x4e01f0) &&
        boltDistance <= 0x7fffffffLL && boltDistance >= -0x7fffffffLL - 1 && VirtualProtect(boltSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        boltStub[0] = 0x48; boltStub[1] = 0xB8;         // mov rax, BoltMatrix ; jmp rax
        *(UINT64*)(boltStub + 2) = (UINT64)&BoltMatrix;
        boltStub[10] = 0xFF; boltStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), boltStub, 12);
        *(INT32*)(boltSite + 1) = (INT32)boltDistance;
        VirtualProtect(boltSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), boltSite, 5);
        Log("sim tick: what an effect is bolted to can be placed for the moment of each picture (mask 268435456)");
    } else {
        Log("sim tick: bolt guard failed (mask 268435456 does nothing)");
    }
    //   329e3f: call aafbd0 (the same update: the matrix taken, a copy on the stack; a bolt of its own matrix)
    BYTE* takeSite = Exe::AtZ(base, 0x329e3f);
    BYTE* takeStub = stub + 0x200;
    INT64 takeDistance = (INT64)(takeStub - (takeSite + 5));
    if (Exe::Calls(base, 0x329e3f, 0xaafbd0) &&
        takeDistance <= 0x7fffffffLL && takeDistance >= -0x7fffffffLL - 1 && VirtualProtect(takeSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        takeStub[0] = 0x48; takeStub[1] = 0xB8;         // mov rax, BoltTake ; jmp rax
        *(UINT64*)(takeStub + 2) = (UINT64)&BoltTake;
        takeStub[10] = 0xFF; takeStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), takeStub, 12);
        *(INT32*)(takeSite + 1) = (INT32)takeDistance;
        VirtualProtect(takeSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), takeSite, 5);
        Log("sim tick: a bolt of its own matrix can be placed for the moment of each picture (mask2 65536)");
    } else {
        Log("sim tick: own-bolt guard failed (mask2 65536 does nothing)");
    }
    //   329faa, 32a48f, 32a19d: call aafbd0 (the ground's, the water vehicle's, the land vehicle's bolt: the place taken)
    {
        static const UINT32 sites[3] = { 0x329faa, 0x32a48f, 0x32a19d };
        void* const fns[3] = { (void*)&GroundBoltTake, (void*)&WaterBoltTake, (void*)&LandBoltTake };
        int done = 0;
        for (int i = 0; i < 3; i++) {
            BYTE* site = Exe::AtZ(base, sites[i]);
            BYTE* s = stub + 0x2a0 + i * 0x20;
            INT64 distance = (INT64)(s - (site + 5));
            if (!Exe::Calls(base, sites[i], 0xaafbd0) ||
                distance > 0x7fffffffLL || distance < -0x7fffffffLL - 1 || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old))
                continue;
            s[0] = 0x48; s[1] = 0xB8;                       // mov rax, fn ; jmp rax
            *(UINT64*)(s + 2) = (UINT64)fns[i];
            s[10] = 0xFF; s[11] = 0xE0;
            FlushInstructionCache(GetCurrentProcess(), s, 12);
            *(INT32*)(site + 1) = (INT32)distance;
            VirtualProtect(site, 5, old, &discarded);
            FlushInstructionCache(GetCurrentProcess(), site, 5);
            done++;
        }
        if (done == 3) Log("sim tick: the ground's, the water vehicle's and the land vehicle's bolts can be placed for the moment of each picture (mask2 2048)");
        else Log("sim tick: vehicle bolt guard: %d of 3 sites (mask2 2048 covers those)", done);
    }
    //   30eec3: call 11e850 (the same update, a skinned piece model: its bones from the physics bodies)
    BYTE* skinnedSite = Exe::AtZ(base, 0x30eec3);
    BYTE* skinnedStub = stub + 0x100;
    INT64 skinnedDistance = (INT64)(skinnedStub - (skinnedSite + 5));
    if (Exe::Calls(base, 0x30eec3, 0x11e850) &&
        skinnedDistance <= 0x7fffffffLL && skinnedDistance >= -0x7fffffffLL - 1 && VirtualProtect(skinnedSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        skinnedStub[0] = 0x48; skinnedStub[1] = 0xB8;   // mov rax, DebrisSkinned ; jmp rax
        *(UINT64*)(skinnedStub + 2) = (UINT64)&DebrisSkinned;
        skinnedStub[10] = 0xFF; skinnedStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), skinnedStub, 12);
        *(INT32*)(skinnedSite + 1) = (INT32)skinnedDistance;
        VirtualProtect(skinnedSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), skinnedSite, 5);
        Log("sim tick: skinned pieces of a broken crate likewise (mask 134217728)");
    } else {
        Log("sim tick: skinned debris guard failed");
    }
    //   30f356: call 7db780 (CVfxPhysicsShapeOperator's update: the body's transform to the particle's matrix)
    BYTE* shapeSite = Exe::AtZ(base, 0x30f356);
    BYTE* shapeStub = stub + 0x160;
    INT64 shapeDistance = (INT64)(shapeStub - (shapeSite + 5));
    static const BYTE expectedShape[4] = { 0x48,0x8d,0x57,0x20 };                   // 30f352: lea rdx,[rdi+0x20]
    if (memcmp(shapeSite - 4, expectedShape, 4) == 0 && Exe::Calls(base, 0x30f356, 0x7db780) &&
        shapeDistance <= 0x7fffffffLL && shapeDistance >= -0x7fffffffLL - 1 && VirtualProtect(shapeSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        shapeStub[0] = 0x48; shapeStub[1] = 0xB8;       // mov rax, ShapeMatrix ; jmp rax
        *(UINT64*)(shapeStub + 2) = (UINT64)&ShapeMatrix;
        shapeStub[10] = 0xFF; shapeStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), shapeStub, 12);
        *(INT32*)(shapeSite + 1) = (INT32)shapeDistance;
        VirtualProtect(shapeSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), shapeSite, 5);
        Log("sim tick: particles that are physics bodies can be drawn for the moment of each picture (mask 1073741824)");
    } else {
        Log("sim tick: physics particle guard failed (mask 1073741824 does nothing)");
    }
    //   16a30b: mov rax,[rcx] | 16a30e: call [rax+0xb0] (the gameplay block's CWindManager::update, rcx = the manager)
    BYTE* windSite = Exe::AtZ(base, 0x16a30e);
    BYTE* windStub = stub + 0x140;
    INT64 windDistance = (INT64)(windStub - (windSite + 5));
    static const BYTE expectedWind[7] = { 0x48,0x8b,0x0d, 0xed,0xe2,0x8e,0x01 };    // 16a304: mov rcx,[rip+0x18ee2ed] = [exe+0x1a585f8]
    // (Xbox build: mov rcx,[rip+disp] reaching the manager's pointer through the table, then the slot-0xc8 call)
    const bool windLoad = Exe::steam ? memcmp(windSite - 10, expectedWind, 7) == 0
                                     : memcmp(windSite - 10, expectedWind, 3) == 0 &&
                                       windSite - 3 + *(INT32*)(windSite - 7) == Exe::AtZ(base, 0x1a585f8);
    if (windLoad && memcmp(windSite - 3, expectedGui, 9) == 0 &&
        windDistance <= 0x7fffffffLL && windDistance >= -0x7fffffffLL - 1 && VirtualProtect(windSite, 6, PAGE_EXECUTE_READWRITE, &old)) {
        windStub[0] = 0x48; windStub[1] = 0xB8;         // mov rax, TickWind ; jmp rax
        *(UINT64*)(windStub + 2) = (UINT64)&TickWind;
        windStub[10] = 0xFF; windStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), windStub, 12);
        windSite[0] = 0xe8;                             // call TickWind ; nop
        *(INT32*)(windSite + 1) = (INT32)windDistance;
        windSite[5] = 0x90;
        VirtualProtect(windSite, 6, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), windSite, 6);
        Log("sim tick: the wind can be taken on for the moment of each picture (mask 536870912)");
    } else {
        Log("sim tick: wind guard failed; the tick's own wind keeps the boundary's time");
    }
    //   37781b: lea rcx,[r14+0x20] | mov r8,r15 | movaps xmm1,xmm6 | 377825: call 377230 (the camera's update: its shake)
    //   Xbox 361ed4: 0x377230 is inlined in 0x361aa0; 361ed4 sets up rcx = item, rdx = r14+0x20, xmm2 = dt, r9 = model,
    //   361ee5 calls 0x361460 (= Steam 0x377090): see XboxCameraShake.
    BYTE* shakeSite = Exe::AtZ(base, 0x377825);
    BYTE* shakeStub = stub + 0x180;
    INT64 shakeDistance = (INT64)(shakeStub - (shakeSite + 5));
    static const BYTE expectedShake[15] = { 0x49,0x8d,0x4e,0x20, 0x4d,0x8b,0xc7, 0x0f,0x28,0xce, 0xe8,0x06,0xfa,0xff,0xff };
    if (Exe::steam && memcmp(shakeSite - 10, expectedShake, 15) == 0 && shakeDistance <= 0x7fffffffLL && shakeDistance >= -0x7fffffffLL - 1 &&
        VirtualProtect(shakeSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        shakeStub[0] = 0x48; shakeStub[1] = 0xB8;       // mov rax, CameraShake ; jmp rax
        *(UINT64*)(shakeStub + 2) = (UINT64)&CameraShake;
        shakeStub[10] = 0xFF; shakeStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), shakeStub, 12);
        *(INT32*)(shakeSite + 1) = (INT32)shakeDistance;
        VirtualProtect(shakeSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), shakeSite, 5);
        Log("sim tick: a camera shake can be kept out of the camera's blend (mask 2147483648)");
    } else if (Exe::xbox) {
        static const BYTE xExpectedShake[17] = { 0x49,0x8d,0x56,0x20, 0x4d,0x03,0xef, 0x4c,0x8b,0xce, 0x49,0x8b,0xcd, 0x41,0x0f,0x28,0xd0 };
        UINT32 xSetupRva = Exe::Rva(0x37781b), xFnRva = Exe::Rva(0x377090);
        BYTE* xCall = xSetupRva ? base + xSetupRva + 17 : nullptr;
        INT64 xDist = xCall ? (INT64)(shakeStub - (xCall + 5)) : 0;
        if (xSetupRva && xFnRva && memcmp(base + xSetupRva, xExpectedShake, sizeof(xExpectedShake)) == 0 &&
            xCall[0] == 0xe8 && *(INT32*)(xCall + 1) == (INT32)(xFnRva - (xSetupRva + 17 + 5)) &&
            xDist <= 0x7fffffffLL && xDist >= -0x7fffffffLL - 1 &&
            VirtualProtect(xCall, 5, PAGE_EXECUTE_READWRITE, &old)) {
            shakeStub[0] = 0x48; shakeStub[1] = 0xB8;   // mov rax, XboxCameraShake ; jmp rax
            *(UINT64*)(shakeStub + 2) = (UINT64)&XboxCameraShake;
            shakeStub[10] = 0xFF; shakeStub[11] = 0xE0;
            FlushInstructionCache(GetCurrentProcess(), shakeStub, 12);
            *(INT32*)(xCall + 1) = (INT32)xDist;
            VirtualProtect(xCall, 5, old, &discarded);
            FlushInstructionCache(GetCurrentProcess(), xCall, 5);
            Log("sim tick: a camera shake can be kept out of the camera's blend (mask 2147483648)");
        } else {
            Log("sim tick: camera shake guard failed (mask 2147483648 does nothing)");
        }
    } else {
        Log("sim tick: camera shake guard failed (mask 2147483648 does nothing)");
    }
    //   56254a: mov rcx,rbx | movss [rbx+0x5c],xmm0 | 562552: call 58d870 (the wave pool's update: its values to the shader's bundle)
    BYTE* waveSite = Exe::AtZ(base, 0x562552);
    BYTE* waveStub = stub + 0x1a0;
    INT64 waveDistance = (INT64)(waveStub - (waveSite + 5));
    static const BYTE expectedWave[13] = { 0x48,0x8b,0xcb, 0xf3,0x0f,0x11,0x43,0x5c, 0xe8,0x19,0xb3,0x02,0x00 };
    if ((Exe::steam ? memcmp(waveSite - 8, expectedWave, 13) == 0
                    : memcmp(waveSite - 8, expectedWave, 8) == 0 && Exe::Calls(base, 0x562552, 0x58d870)) &&
        waveDistance <= 0x7fffffffLL && waveDistance >= -0x7fffffffLL - 1 &&
        VirtualProtect(waveSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        waveStub[0] = 0x48; waveStub[1] = 0xB8;         // mov rax, WavePoolBundle ; jmp rax
        *(UINT64*)(waveStub + 2) = (UINT64)&WavePoolBundle;
        waveStub[10] = 0xFF; waveStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), waveStub, 12);
        *(INT32*)(waveSite + 1) = (INT32)waveDistance;
        VirtualProtect(waveSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), waveSite, 5);
        Log("sim tick: the waves of the sea can be taken on for the moment of each picture (mask2 1)");
    } else {
        Log("sim tick: wave pool guard failed (mask2 1 does nothing)");
    }
    //   1ac409: call aae950 (CBoxLight's update: its texture sheet moved on by the clock's game dt)
    BYTE* sheetSite = Exe::AtZ(base, 0x1ac409);
    BYTE* sheetStub = stub + 0x300;
    INT64 sheetDistance = (INT64)(sheetStub - (sheetSite + 5));
    if (Exe::Calls(base, 0x1ac409, 0xaae950) &&
        sheetDistance <= 0x7fffffffLL && sheetDistance >= -0x7fffffffLL - 1 && VirtualProtect(sheetSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        sheetStub[0] = 0x48; sheetStub[1] = 0xB8;       // mov rax, BoxSheetAdvance ; jmp rax
        *(UINT64*)(sheetStub + 2) = (UINT64)&BoxSheetAdvance;
        sheetStub[10] = 0xFF; sheetStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), sheetStub, 12);
        *(INT32*)(sheetSite + 1) = (INT32)sheetDistance;
        VirtualProtect(sheetSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), sheetSite, 5);
        Log("sim tick: the box lights' texture sheets can run on each picture's own time (mask2 8192)");
    } else {
        Log("sim tick: box light sheet guard failed (mask2 8192 does nothing)");
    }
    //   igSceneRenderPass's vtable (exe+0x1677700), +0xc8: afcc90; igFullScreenRenderPass's (exe+0x167a480), +0xc8: afc7e0
    UINT64* sceneSlot = (UINT64*)Exe::AtZ(base, 0x16777c8);
    UINT64* fullScreenSlot = (UINT64*)Exe::AtZ(base, 0x167a548);
    if (*sceneSlot == (UINT64)(Exe::AtZ(base, 0xafcc90)) &&
        *fullScreenSlot == (UINT64)(Exe::AtZ(base, 0xafc7e0)) && VirtualProtect(sceneSlot, 8, PAGE_READWRITE, &old)) {
        realScenePassList = (PassListFn)(Exe::AtZ(base, 0xafcc90));
        *sceneSlot = (UINT64)&ScenePassList;
        VirtualProtect(sceneSlot, 8, old, &discarded);
        if (VirtualProtect(fullScreenSlot, 8, PAGE_READWRITE, &old)) {
            realFullScreenPassList = (PassListFn)(Exe::AtZ(base, 0xafc7e0));
            *fullScreenSlot = (UINT64)&FullScreenPassList;
            VirtualProtect(fullScreenSlot, 8, old, &discarded);
        }
        Log("sim tick: the water's passes can be left out of the pictures between ticks (mask2 16384)");
    } else {
        Log("sim tick: render pass guard failed (mask2 16384 does nothing)");
    }
    //   16a3ca: call 30e5d0 (the frame's own draw stage 0; checked with the stages above)
    BYTE* stageSite = Exe::AtZ(base, 0x16a3ca);
    BYTE* stageStub = stub + 0xc0;
    INT64 stageDistance = (INT64)(stageStub - (stageSite + 5));
    bool stageOurs = false;
    if (stageDistance <= 0x7fffffffLL && stageDistance >= -0x7fffffffLL - 1 && VirtualProtect(stageSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
        stageOurs = true;
        stageStub[0] = 0x48; stageStub[1] = 0xB8;       // mov rax, TickStage0 ; jmp rax
        *(UINT64*)(stageStub + 2) = (UINT64)&TickStage0;
        stageStub[10] = 0xFF; stageStub[11] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), stageStub, 12);
        *(INT32*)(stageSite + 1) = (INT32)stageDistance;
        VirtualProtect(stageSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), stageSite, 5);
        Log("sim tick: a tick's own picture can have the shaders' time of its moment (mask 67108864)");
    } else {
        Log("sim tick: stage 0 not redirected (mask 67108864 does nothing)");
    }
    //   32ae7c, 32b00e: movss xmm0, [rdi+28h] (an effect's model's time takes off the clock's game dt: see ModelDtAt)
    static const UINT32 dtSites[2] = { 0x32ae7c, 0x32b00e };
    static const BYTE expectedDt[5] = { 0xf3, 0x0f, 0x10, 0x47, 0x28 };
    bool dtMatch = stageOurs;                               // (a tick's own picture's stage 0 must come through TickStage0)
    // (the Xbox build's first site reads [rbx+0x28]: movss xmm0,[reg+0x28] with any base register but rsp / rbp; the
    // stub below moves each site's own 5 bytes)
    for (int i = 0; i < 2 && dtMatch; i++) {
        const BYTE* d = Exe::AtZ(base, dtSites[i]);
        dtMatch = Exe::steam ? memcmp(d, expectedDt, 5) == 0
                             : memcmp(d, expectedDt, 3) == 0 && (d[3] & 0xf8) == 0x40 && (d[3] & 7) != 4 && (d[3] & 7) != 5 &&
                               d[4] == 0x28;
    }
    if (dtMatch) {
        volatile LONG* flag = (volatile LONG*)(stub + 0x3f0);
        volatile float* value = (volatile float*)(stub + 0x3f4);
        *flag = 0;
        *value = 0.0f;
        for (int i = 0; i < 2; i++) {
            BYTE* site = Exe::AtZ(base, dtSites[i]);
            BYTE* s = stub + 0x240 + i * 0x20;
            INT64 to = (INT64)(s - (site + 5));
            s[0] = 0x83; s[1] = 0x3d;                       // cmp dword [rip+flag], 0
            *(INT32*)(s + 2) = (INT32)((BYTE*)flag - (s + 7));
            s[6] = 0x00;
            s[7] = 0x75; s[8] = 0x0a;                       // jne ours
            memcpy(s + 9, site, 5);                         // movss xmm0, [reg+28h] (the site's own instruction)
            s[14] = 0xe9; *(INT32*)(s + 15) = (INT32)((site + 5) - (s + 19));   // jmp back
            s[19] = 0xf3; s[20] = 0x0f; s[21] = 0x10; s[22] = 0x05;            // ours: movss xmm0, [rip+value]
            *(INT32*)(s + 23) = (INT32)((BYTE*)value - (s + 27));
            s[27] = 0xe9; *(INT32*)(s + 28) = (INT32)((site + 5) - (s + 32));   // jmp back
            FlushInstructionCache(GetCurrentProcess(), s, 32);
            if (to > 0x7fffffffLL || to < -0x7fffffffLL - 1 || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
                Log("sim tick: model time site %d not redirected", i);
                continue;
            }
            site[0] = 0xe9; *(INT32*)(site + 1) = (INT32)to;
            VirtualProtect(site, 5, old, &discarded);
            FlushInstructionCache(GetCurrentProcess(), site, 5);
        }
        modelDtValue = value;
        modelDtUse = flag;
        Log("sim tick: an effect's model's own time can follow what each picture's stage 0 saw (mask2 256)");
    } else {
        Log("sim tick: model time guard failed (mask2 256 does nothing)");
    }
    // The gameplay block's own effect calls: 16a0b2 call 316b50 | 16a0c5 call 30e930 | 16a290 call 30e930.
    static const UINT32 effectSites[3][2] = { { 0x16a0b2, 0x316b50 }, { 0x16a0c5, 0x30e930 }, { 0x16a290, 0x30e930 } };
    BYTE* effectStubs[2] = { stub + 0x40, stub + 0x60 };
    for (int i = 0; i < 3; i++)
        if (!Exe::Calls(base, effectSites[i][0], effectSites[i][1])) {
            Log("sim tick: effects guard failed; effects keep standing still between ticks (mask 4096 does nothing)");
            return;
        }
    for (int i = 0; i < 2; i++) {
        effectStubs[i][0] = 0x48; effectStubs[i][1] = 0xB8;             // mov rax, wrapper ; jmp rax
        *(UINT64*)(effectStubs[i] + 2) = i ? (UINT64)&TickVfxPhase : (UINT64)&TickVfxBegin;
        effectStubs[i][10] = 0xFF; effectStubs[i][11] = 0xE0;
    }
    FlushInstructionCache(GetCurrentProcess(), stub + 0x40, 0x40);
    for (int i = 0; i < 3; i++) {
        BYTE* effectSite = Exe::AtZ(base, effectSites[i][0]);
        INT64 effectDistance = (INT64)(effectStubs[i ? 1 : 0] - (effectSite + 5));
        if (effectDistance > 0x7fffffffLL || effectDistance < -0x7fffffffLL - 1 || !VirtualProtect(effectSite, 5, PAGE_EXECUTE_READWRITE, &old)) {
            Log("sim tick: effects site %d not redirected", i);
            continue;
        }
        *(INT32*)(effectSite + 1) = (INT32)effectDistance;
        VirtualProtect(effectSite, 5, old, &discarded);
        FlushInstructionCache(GetCurrentProcess(), effectSite, 5);
    }
    Log("sim tick: effects can be given the time of each picture (mask 4096)");
}

}  // namespace SimTick
