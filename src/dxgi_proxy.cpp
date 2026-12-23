// dxgi_proxy.cpp - native DXGI FPS HUD (Crash N. Sane Trilogy)
// Forwards all dxgi.dll exports to the system DLL, wraps swapchain creation,
// counts presents, and draws an FPS counter into the game's own backbuffer.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <intrin.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <dxgi1_4.h>    // (IDXGISwapChain3: the ResizeBuffers1 detour)
#include <dxgi1_5.h>    // (IDXGIFactory5: whether Windows lets a flip-model swap chain tear)
#include <d3d11_1.h>
#include "hud_font_load.h"   // the FPS counter's font, made at start from the game's own PAK (no game art here)
#include "hud_shaders.h" // compiled D3D11 shaders for the FPS counter (built from hud_shaders.hlsl)


static HMODULE g_real = nullptr;
static char g_logPath[MAX_PATH] = { 0 };   // fix\fix.log, UTF-8; empty = no files (see DllMain)

// ---------------- the fix folder's files ----------------
// The fix's paths are UTF-8 and every file of the fix folder is opened through the wide API, so a game folder with any
// letters works (the ANSI API would turn letters outside the system's code page into '?'). Every path is built from
// g_logPath's folder plus a short name; DllMain leaves g_logPath empty (no files at all) when that would not fit in
// MAX_PATH, so no path of the fix can overflow its buffer.
static const size_t kLongestFixName = 64;  // the longest name put after the fix folder (a sheet's .tmp: 41 characters)
static bool FixWide(const char* path, wchar_t* out, int n) {
    if (!g_logPath[0]) return false;                    // (no fix folder: no files at all, see DllMain)
    return path && path[0] && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, out, n) > 0;
}
static FILE* FixOpen(const char* path, const wchar_t* mode) {
    wchar_t w[MAX_PATH];
    FILE* f = nullptr;
    if (!FixWide(path, w, MAX_PATH) || _wfopen_s(&f, w, mode) != 0) return nullptr;
    return f;
}
static DWORD FixAttributes(const char* path) {
    wchar_t w[MAX_PATH];
    return FixWide(path, w, MAX_PATH) ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
}
static bool FixDelete(const char* path) {
    wchar_t w[MAX_PATH];
    return FixWide(path, w, MAX_PATH) && DeleteFileW(w);
}
static bool FixMove(const char* from, const char* to) {  // (replaces `to`: a file is written as .tmp, then moved)
    wchar_t a[MAX_PATH], b[MAX_PATH];
    return FixWide(from, a, MAX_PATH) && FixWide(to, b, MAX_PATH) && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
}
static bool FixMakeFolder(const char* path) {
    wchar_t w[MAX_PATH];
    return FixWide(path, w, MAX_PATH) && (CreateDirectoryW(w, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS);
}
// `data` written to `path` whole or not at all: to a .tmp of this process, then moved over `path`.
static bool FixWriteWhole(const char* path, const void* data, size_t size) {
    char tmp[MAX_PATH];
    if (sprintf_s(tmp, "%s.%lu.tmp", path, GetCurrentProcessId()) < 0) return false;
    FILE* f = FixOpen(tmp, L"wb");
    bool ok = f && fwrite(data, 1, size, f) == size;
    if (f && fclose(f) != 0) ok = false;
    if (ok && FixMove(tmp, path)) return true;
    FixDelete(tmp);
    return false;
}

static SRWLOCK g_logLock = SRWLOCK_INIT;   // (lines come from the game's, the render, the loading and the fix's threads)
static void Log(const char* fmt, ...) {
    if (!g_logPath[0]) return;
    AcquireSRWLockExclusive(&g_logLock);
    FILE* f = FixOpen(g_logPath, L"a");
    if (f) {
        va_list ap; va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------- fix folder and built-in feature configuration ----------------
// All runtime files (log fix.log, the player's settings in settings.txt, remembered MAX FPS in maxfps_last.txt, and
// generated DDS caches) live in FIX_FOLDER beside dxgi.dll.
// Feature switches (*.on) are answered directly from kReleaseOn[] without checking disk, and simulation
// interpolation masks are fixed constants below (every rendered frame interpolates between two computed
// 60 Hz simulation states, one step behind, for uniform frame pacing).
#define FIX_FOLDER "fix"
#define SHEET_DIR ""                                    // generated DDS sheets live directly inside FIX_FOLDER
static const char* const kReleaseOn[] = { "simtick60.on", "keyboardfix.on", "soundfreeze.on",
                                          "turnowner.on",     // same-update turning ownership tie-breaker
                                          "turnlast.on",      // defer turning handler updates to end of state walk
                                          "devicepoll.on",    // DirectInput HID scan only on device arrival/removal
                                          "lookatkeep.on",    // preserve yaw on vertical look-at directions
                                          "networkpool.on",   // raise MP_NETWORK pool from 4820 to 8192 KiB
                                          "leaderentries.on", // fix leaderboard entry list ownership leak
                                          "walkorder.on",     // deterministic address-sorted behavior state walk
                                          "fadestep.on",      // screen fades on the 60 Hz steps above 60 FPS (vehicle start)
                                          "soundcb.on",       // sound-finished script callbacks on the game's stepped clock
                                          "dropshadow.on",    // Crash's round drop shadow kept after a time-trial restart
                                          "tallyjump.on",     // keyboard Jump speeds up the Crash 1 level-end crate drop
                                          "fallsoundfix.on",  // a looping sound restarted at its own stop ends with the stop (falling wind)
                                          "vfxmodelspawn.on", // newly spawned VFX models run their first update even at dt=0
                                          "buttonicons.on" };  // a pad Steam had not named when the game asked is asked again
// Built-in simulation interpolation bitmasks (see sim_tick.h):
//   kNoFileMask:  interpolated entities, bones, effects, particles, attachments, camera, and audio/timing fixes.
//   kNoFileMask2: includes HUD fruit/crate sheets (bits 1, 3), vehicle/water/ground bolts (bit 11),
//                 per-frame visual-data blending (bit 12), box-light sheet timing (bit 13), effect starts on the
//                 ticks (bit 19), even pacing (bit 22),
//                 interpolated underwater caustic sheet (bit 24), and camera-space interpolation (bit 31).
static const UINT32 kNoFileMask = 4294024775u, kNoFileMask2 = 2169503739u;
static DWORD ReleaseFileAttributes(const char* path) {
    const char* name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    size_t length = strlen(name);
    if (length > 3 && _stricmp(name + length - 3, ".on") == 0) {
        for (size_t i = 0; i < sizeof(kReleaseOn) / sizeof(kReleaseOn[0]); i++)
            if (_stricmp(name, kReleaseOn[i]) == 0) return FILE_ATTRIBUTE_NORMAL;
        return INVALID_FILE_ATTRIBUTES;
    }
    return FixAttributes(path);
}
#define GetFileAttributesA ReleaseFileAttributes

// ---------------- target executable identification ----------------
// All exe RVAs in this source are those of the Steam build identified by PE TimeDateStamp kLinkStamp.
// Steam's DRM stub leaves .text encrypted during DllMain and decrypts it at the exe entry point, so exe hooks
// are deferred to LateInstall() once CodeInPlace() succeeds.
// The Xbox (Game Pass PC) build is a newer build of the same game with its own addresses. xbox_addrs.inc maps the
// Steam RVAs this source uses to that build's; Exe::Rva / Exe::At translate them (on Steam they pass through
// unchanged). Where the Xbox compiler inlined a hooked call, used other registers or other vtable slots, the piece
// has its own Xbox guards and patches.
namespace Exe {
static const UINT32 kLinkStamp = 1532010614u;           // PE TimeDateStamp of the supported Steam build
static const UINT32 kXboxLinkStamp = 1747885562u;       // PE TimeDateStamp of the supported Xbox build (v1.0.3.0)
static bool steam = false;                              // true if the host exe matches kLinkStamp
static bool xbox = false;                               // true if the host exe matches kXboxLinkStamp
static UINT32 stamp = 0;
#include "xbox_addrs.inc"

// The running build's RVA for a Steam RVA: the same on Steam, from xbox_addrs.inc on the Xbox build, 0 if unknown.
static UINT32 Rva(UINT32 steamRva) {
    if (steam) return steamRva;
    if (!xbox) return 0;
    size_t lo = 0, hi = sizeof(kXboxTable) / sizeof(kXboxTable[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (kXboxTable[mid][0] == steamRva) return kXboxTable[mid][1];
        if (kXboxTable[mid][0] < steamRva) lo = mid + 1; else hi = mid;
    }
    return 0;
}

// base + the running build's RVA for a Steam RVA, or nullptr when that build has none.
static BYTE* At(BYTE* base, UINT32 steamRva) {
    UINT32 r = Rva(steamRva);
    return base && r ? base + r : nullptr;
}

// The same, but an address the build has no counterpart for resolves to a page of zeros (never written by the game,
// never code): for code converted address by address (sim_tick.h), a guard on it fails and a pointer read there is null.
__declspec(align(4096)) static BYTE kZeroPage[4096] = { 0 };
static BYTE* AtZ(BYTE* base, UINT32 steamRva) {
    BYTE* p = At(base, steamRva);
    return p ? p : kZeroPage;
}

// A virtual function's byte offset in an engine (ig*) class's vtable: the Xbox build's common base class has three
// more virtuals, so every slot from 0xa0 on is 0x18 further there (0xa0 -> 0xb8, 0xd8 -> 0xf0 ...; 0x98 and below
// unchanged). Steam: as given.
static UINT32 Slot(UINT32 steamOffset) {
    return xbox && steamOffset >= 0xa0 ? steamOffset + 0x18 : steamOffset;
}

static void Init() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    stamp = *(UINT32*)(base + *(INT32*)(base + 0x3c) + 8);
    steam = stamp == kLinkStamp;
    if (steam) {
        Log("exe: linked %u, the Steam build", stamp);
    } else if (stamp == kXboxLinkStamp) {
        const UINT32 image = *(UINT32*)(base + *(INT32*)(base + 0x3c) + 24 + 56);   // SizeOfImage, for the log
        xbox = true;
        Log("exe: linked %u (image 0x%x), the Xbox (Game Pass PC) build", stamp, image);
    } else {
        // On any other build, act as a transparent DXGI pass-through (no hooks, no cap, no FPS counter).
        Log("exe: linked %u: not the Steam or Xbox version this fix is made for: the fix stays OFF (no fixes, no FPS counter)", stamp);
    }
}

// `call target` at `site`? (Steam RVAs, translated for the running build: an unknown one = false)
static bool Calls(BYTE* base, UINT32 site, UINT32 target) {
    const UINT32 s = Rva(site), t = Rva(target);
    if (!s || !t) return false;
    const BYTE* p = base + s;
    return p[0] == 0xe8 && *(const INT32*)(p + 1) == (INT32)(t - (s + 5));
}

// Is the exe's code there yet? (The call the tick hangs on: the wrapper decrypts the code at the exe's entry.)
static bool CodeInPlace(BYTE* base) {
    return Calls(base, 0x27c9b, 0x28130);
}
}  // namespace Exe

static void LateInstall(const char* from);   // (the pieces, once the exe's code is in place)

// ---------------- real function pointers ----------------
typedef HRESULT(WINAPI* PFN_CreateDXGIFactory)(REFIID, void**);
typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
typedef HRESULT(WINAPI* PFN_CreateDXGIFactory2)(UINT, REFIID, void**);
static PFN_CreateDXGIFactory  pCreateDXGIFactory = nullptr;
static PFN_CreateDXGIFactory1 pCreateDXGIFactory1 = nullptr;
static PFN_CreateDXGIFactory2 pCreateDXGIFactory2 = nullptr;

// ---------------- HUD state ----------------
// The FPS counter is rendered directly with D3D11 on the game's device (avoiding Direct2D / D3D10 device-context
// interop, which causes RTSS to misclassify the game as D3D10 and hide its overlay). Modified D3D11 pipeline state
// is saved before drawing and restored immediately after via HudStateBackup.
static ID3D11Device* g_hudDev = nullptr;
static ID3D11DeviceContext* g_hudCtx = nullptr;
static ID3D11VertexShader* g_hudVS = nullptr;
static ID3D11PixelShader* g_hudPS = nullptr;
static ID3D11InputLayout* g_hudLayout = nullptr;
static ID3D11Buffer* g_hudVB = nullptr;
static ID3D11SamplerState* g_hudSampler = nullptr;
static ID3D11BlendState* g_hudBlend = nullptr;
static ID3D11RasterizerState* g_hudRaster = nullptr;
static ID3D11DepthStencilState* g_hudDepth = nullptr;
static ID3D11ShaderResourceView* g_fontView = nullptr;      // game-font atlas for the FPS counter (premultiplied RGBA, cream)
static ID3D11ShaderResourceView* g_fontViewRed = nullptr;   // same atlas tinted red, used while uncapped physics is active
static int g_fontW = 0, g_fontH = 0;                     // atlas dimensions
static bool g_hudReady = false;
static const int kHudMaxQuads = 64;
static float g_fontBuiltScale = 0.0f;      // the scale the atlas was made at (BuildHudFont)
static double g_fps = 0.0;

static LARGE_INTEGER g_qpcFreq, g_qpcLast;
static int g_frameCount = 0;
static bool g_hudInitTried = false;

// ---------------- swap-chain back-buffer RTV cache ----------------
static HMODULE g_selfModule = nullptr;

// per-back-buffer render target views
struct TargetEntry { ID3D11Texture2D* tex; ID3D11RenderTargetView* view; };
static TargetEntry g_targets[4] = {};
static int g_targetCount = 0;

// ---------------- present stats ----------------
static LARGE_INTEGER g_statLast = {};
static int g_statFrames = 0;
static double g_statGapSum = 0.0;
static double g_statGapMin = 1e9, g_statGapMax = 0.0;
static LARGE_INTEGER g_prevPresent = {};
static int g_getBufferGame = 0;
static int g_presentTick = 0;
static UINT g_lastFlags = 0, g_lastInterval = 0;

// ---------------- FPS cap and RTSS limit tracking ----------------
static volatile LONG g_effectiveFpsCap = 0; // Published cap: 0 = uncapped.
// RTSS frame limit (fps * 100; 0 if inactive). Read directly from [Framerate] Limit / LimitDenominator in
// Profiles\<exe>.cfg (falling back to Profiles\Global) relative to the loaded RTSSHooks64.dll directory.
static volatile LONG g_rtssCapX100 = 0;
static int g_refreshHz = 0;
static LONGLONG g_qpcFreqCap = 0;
static LONGLONG g_capNextQpc = 0;     // limiter schedule: QPC time of the next present slot
static int g_capScheduleFps = 0;      // cap the schedule was started for
static int g_stickyCapFps = 0;
static void* g_optVec = nullptr;   // MAX FPS option vector, set by OptListAddHandler

static int GetRefreshHz();

// Live MAX FPS value captured from the option manager (key 3) by a trampoline on the
// engine's set-value function (exe+0x195900). The committed field at vec+0x40 cannot
// express "0 = uncapped": the engine's getter maps 0 to sync interval 1 (= refresh rate)
// before committing. The manager value is the raw selection (0 or a MAX FPS list entry)
// and updates as soon as a value is picked. -1 = not captured yet.
static volatile LONG g_menuFpsValue = -1;

// Derive the currently applied fps from the committed option-object field (raw interval).
static int FieldDerivedFps() {
    if (!g_optVec) return -1;
    __try {
        int field = *(int*)((BYTE*)g_optVec + 0x40);
        if (field < 0 || field > 2000) return -1;
        if (field == 0) return 0;                     // uncapped
        int refresh = GetRefreshHz();
        if (refresh <= 0) return -1;
        int fps = refresh / field;
        if (fps < 1 || fps > 2000) return -1;
        return fps;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_optVec = nullptr;
        return -1;
    }
}

static int GetMenuSelectedFps() {
    LONG sel = InterlockedCompareExchange(&g_menuFpsValue, 0, 0);
    if (sel == 0) return 0;                           // explicit uncapped
    if (sel > 0 && sel <= 2000) return (int)sel;      // live MAX FPS selection
    return FieldDerivedFps();                         // fallback: committed interval
}


// The engine reports the MAX FPS selection only when the options menu is built or
// changed, and its Present interval is 1 for both the refresh rate and uncapped. To preserve the
// selection across launches, the proxy stores it in FIX_FOLDER\maxfps_last.txt.
// If the file does not exist yet (first launch), the fix defaults to uncapped (0)
// and writes it out once running so the options menu opens on that selection.
static char g_lastCapPath[MAX_PATH] = { 0 };   // FIX_FOLDER\maxfps_last.txt
static LONG g_savedMenuFps = -1;               // value currently in that file

static void LoadLastMenuFps() {
    if (!g_lastCapPath[0]) return;
    if (GetFileAttributesA(g_lastCapPath) == INVALID_FILE_ATTRIBUTES) {
        InterlockedExchange(&g_menuFpsValue, 0);
        Log("no MAX FPS selection remembered (the fix's first start here): uncapped");
        return;
    }
    // Accept 0 (uncapped) or 30..2000 (covers all menu entries and monitors above 720 Hz); anything else defaults to uncapped.
    FILE* f = FixOpen(g_lastCapPath, L"r");
    if (!f) return;
    int v = -1;
    if (fscanf_s(f, "%d", &v) == 1 && (v == 0 || (v >= 30 && v <= 2000))) {
        g_savedMenuFps = v;
        InterlockedExchange(&g_menuFpsValue, v);
        Log("last MAX FPS selection restored: %d (0 = uncapped)", v);
    } else {
        InterlockedExchange(&g_menuFpsValue, 0);
        Log("maxfps_last.txt holds no MAX FPS the fix takes (0 or 30 .. 2000): uncapped");
    }
    fclose(f);
}

static void SaveLastMenuFps() {
    LONG sel = InterlockedCompareExchange(&g_menuFpsValue, 0, 0);
    if (sel < 0 || sel > 2000 || sel == g_savedMenuFps || !g_lastCapPath[0]) return;
    g_savedMenuFps = sel;                      // (also after a failed write: it is not tried again every frame)
    FILE* f = FixOpen(g_lastCapPath, L"w");
    if (f) {
        fprintf(f, "%d\n", (int)sel);           // (text mode writes "\n" as CR LF)
        fclose(f);
    }
}

// The monitor the game's window is on (its window from the swap chain's creation), not the primary monitor: on a PC
// with two monitors the game can run on the faster one.
static HWND g_gameWindow = nullptr;
static HMONITOR g_refreshMonitor = nullptr;            // the monitor g_refreshHz was read from

static HMONITOR GameMonitor(char* device, size_t size) {   // device: "\\.\DISPLAYn", or "" for the primary monitor
    device[0] = 0;
    HMONITOR monitor = MonitorFromWindow(g_gameWindow, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXA info = {};
    info.cbSize = sizeof(info);
    if (g_gameWindow && monitor && GetMonitorInfoA(monitor, &info)) strcpy_s(device, size, info.szDevice);
    return monitor;
}

static int GetMaxRefreshForMode(UINT w, UINT h) {
    char device[CCHDEVICENAME + 1];
    GameMonitor(device, sizeof(device));
    const char* dev = device[0] ? device : nullptr;
    if (!w || !h) {
        DEVMODEA cur = {};
        cur.dmSize = sizeof(cur);
        if (EnumDisplaySettingsA(dev, ENUM_CURRENT_SETTINGS, &cur)) { w = cur.dmPelsWidth; h = cur.dmPelsHeight; }
    }
    DEVMODEA dm = {};
    dm.dmSize = sizeof(dm);
    DWORD best = 0;
    for (DWORD i = 0; EnumDisplaySettingsA(dev, i, &dm); i++) {
        if (w && (dm.dmPelsWidth != w || dm.dmPelsHeight != h)) continue;
        if (dm.dmDisplayFrequency <= 1) continue;
        if (dm.dmDisplayFrequency > best) best = dm.dmDisplayFrequency;
    }
    return (int)best;
}

// The refresh rate the game's monitor runs at now (in fullscreen the fix has switched it to its mode's highest rate; in a
// window it is the rate set in Windows, which can be below the highest). Read again when the window is on another
// monitor (looked at once a second) or after a mode change (ResizeTarget / ResizeBuffers / SetFullscreenState set
// g_refreshHz to 0).
static int GetRefreshHz() {
    static ULONGLONG lookedAt = 0;
    ULONGLONG now = GetTickCount64();
    if (g_refreshHz && now - lookedAt >= 1000) {
        lookedAt = now;
        if (MonitorFromWindow(g_gameWindow, MONITOR_DEFAULTTOPRIMARY) != g_refreshMonitor) g_refreshHz = 0;
        else {   // (the same monitor at another rate: leaving exclusive fullscreen was once read mid-change, 60 for 480)
            char device[CCHDEVICENAME + 1];
            GameMonitor(device, sizeof(device));
            DEVMODEA cur = {};
            cur.dmSize = sizeof(cur);
            if (EnumDisplaySettingsA(device[0] ? device : nullptr, ENUM_CURRENT_SETTINGS, &cur) && cur.dmDisplayFrequency > 1 &&
                (int)cur.dmDisplayFrequency != g_refreshHz) g_refreshHz = 0;
        }
    }
    if (!g_refreshHz) {
        char device[CCHDEVICENAME + 1];
        g_refreshMonitor = GameMonitor(device, sizeof(device));
        DEVMODEA cur = {};
        cur.dmSize = sizeof(cur);
        int hz = EnumDisplaySettingsA(device[0] ? device : nullptr, ENUM_CURRENT_SETTINGS, &cur)
                     && cur.dmDisplayFrequency > 1 ? (int)cur.dmDisplayFrequency : GetMaxRefreshForMode(0, 0);
        g_refreshHz = hz;
        lookedAt = now;
        Log("monitor refresh: %d Hz (as it runs now, monitor %s)", hz, device[0] ? device : "primary");
    }
    return g_refreshHz;
}

static double QpcLimitTo(int fps) {                    // (returns how long it waited, ms; 0 = the frame was late)
    if (fps <= 0) return 0.0;
    double waited = 0.0;
    LARGE_INTEGER now, freq;
    if (!g_qpcFreqCap) { QueryPerformanceFrequency(&freq); g_qpcFreqCap = freq.QuadPart; }
    QueryPerformanceCounter(&now);
    freq.QuadPart = g_qpcFreqCap;
    // Presents are paced on a fixed schedule, one slot per period, so a frame that
    // ran long is followed by a shorter wait and the average stays at the cap
    // (measuring from the previous present instead lost every overrun for good).
    // A frame more than one period late restarts the schedule: no catch-up burst.
    LONGLONG period = freq.QuadPart / fps;
    LONGLONG slot = g_capNextQpc;
    if (fps != g_capScheduleFps || !slot || now.QuadPart - slot > period) {
        g_capScheduleFps = fps;
        slot = now.QuadPart;
    } else if (now.QuadPart < slot) {
        double remainMs = (double)(slot - now.QuadPart) * 1000.0 / (double)freq.QuadPart;
        waited = remainMs;
        if (remainMs > 2.0) Sleep((DWORD)(remainMs - 1.5));
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= slot) break;
            YieldProcessor();
        }
    }
    g_capNextQpc = slot + period;
    return waited;
}

#include "vblank_clock.h"       // the game's monitor's beat, for caps that are a whole fraction of its refresh rate

// The monitor's rhythm for the game's steps at caps of 20..60 (sim_tick.h, even steps). While the monitor paces each
// picture (vsync at a cap at the refresh rate, the beat at a whole fraction of it, or the beat at every refresh while
// vsync is forced off outside the game), every picture stays exactly n
// refreshes, so each step of the game lasts n refreshes of this monitor, not 1/cap of the PC's clock. A "60 Hz"
// monitor runs at 59.95: with 1/60 steps the game fell a step behind real time every ~20 s and caught up with two
// steps in one picture (a jump every ~20 s, seen in sideways levels; a tester's report: stutter at 60 Hz only).
static volatile LONG g_pictureRefreshes = 0;   // n while the monitor paces the pictures (n refreshes each), else 0
static volatile LONG g_presentOccluded = 0;    // 1 = the last present came back DXGI_STATUS_OCCLUDED (window hidden)
static bool g_vsyncForcedOff = false;          // vsync found forced off outside the game (cap at the refresh rate)
static double PictureUnits() {                 // one picture's time on the screen, the game's 8192 Hz units; 0 = none
    const LONG n = InterlockedCompareExchange(&g_pictureRefreshes, 0, 0);
    LONGLONG beat;
    double period;
    if (n <= 0 || !g_qpcFreqCap || !VblankClock::Get(&beat, &period) || period <= 0.0) return 0.0;
    return 8192.0 * (double)n * period / (double)g_qpcFreqCap;
}

// A cap that is a whole fraction of the refresh rate (n refreshes per picture), paced by the monitor's beat: each
// present goes a tenth of a refresh after the refresh before the one it is meant for (n refreshes after the last
// picture's), with interval 1, so the picture is ready well before that refresh and lands on it: in borderless and
// exclusive fullscreen it flips there; in a window the compositor composes as soon as a picture is ready and makes
// that refresh only with a picture ready early enough (with the present half a refresh before the refresh, the ready
// moment fell right on that limit: 50 on 100 Hz, 18 pictures in 20 s a refresh early or late; none from here). A
// frame that comes later presents at once, as with the QPC limiter, and the next one counts from the refresh it lands
// on. The first picture after the QPC limiter paced goes no earlier than the limiter's next slot, and the limiter's
// schedule follows the last picture here, so neither switch lets two pictures out at once. False = the beat is not
// usable (not steady, or faster than the cap): the QPC limiter paces.
static LONGLONG g_beatTarget = 0;                       // the refresh the last picture was meant for (QPC), 0 = none
static bool BeatPace(int n, int limitFps) {
    LONGLONG beat;
    double period;
    if (!VblankClock::Get(&beat, &period) || period <= 0.0 ||
        (double)g_qpcFreqCap / (period * n) > (double)limitFps * 1.002) {
        g_beatTarget = 0;
        return false;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const double b = (double)beat, t = (double)now.QuadPart;
    double target;
    if (g_beatTarget) {
        target = b + floor(((double)g_beatTarget - b) / period + 0.5) * period + n * period;
    } else {
        const double notBefore = g_capNextQpc && g_capScheduleFps == limitFps ? (double)g_capNextQpc : 0.0;
        target = b + ceil(((notBefore > t + 0.5 * period ? notBefore : t + 0.5 * period) - b) / period) * period;
    }
    const double release = target - 0.9 * period;          // (a tenth of a refresh after the refresh before it)
    if (t >= release) {
        target = b + ceil((t + 0.25 * period - b) / period) * period;   // (lands on the first refresh a quarter away)
    } else {
        const LONGLONG releaseQpc = (LONGLONG)release;
        const double remainMs = (release - t) * 1000.0 / (double)g_qpcFreqCap;
        if (remainMs > 2.0) Sleep((DWORD)(remainMs - 1.5));
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= releaseQpc) break;
            YieldProcessor();
        }
    }
    g_beatTarget = (LONGLONG)target;
    QueryPerformanceCounter(&now);
    g_capNextQpc = now.QuadPart + g_qpcFreqCap / limitFps;   // (the limiter's next slot, if it paces the next one)
    g_capScheduleFps = limitFps;
    return true;
}

static void LogMenuState();

// Pacing: engine requests interval = refresh/fps from the in-game MAX FPS option.
// Exclusive-fullscreen ignores vblank intervals >1 (and in a window they proved
// unreliable), so a cap that is a whole fraction of the refresh rate is paced by the
// monitor's beat (BeatPace) with interval 1, or by the QPC limiter with interval 1
// while the beat is not usable; any other cap by the QPC limiter with interval 0; a
// cap AT the refresh rate by vsync, interval 1, as in the unmodified game, while the
// game keeps up (see PresentPacing).
// A "sticky" cap survives display-mode switches, which reset the engine interval to
// 1 (uncapped); explicit uncapped (0) clears it.
namespace SimTick { static bool LoadHold60(); }   // (a load above 60 runs at 60 FPS: PresentPacing, sim_tick.h)

// FPS counter side and Uncapped Physics switch. The counter is always shown (in the game's own font) so a video
// always proves the fix is running. Both values come from FIX_FOLDER\settings.txt (LoadSettings, below), read once at
// the game's start and never changed while it runs: the game's menus have no row of the fix's.
// Uncapped Physics is a switch for the uncapped speedrun category: when On and the effective cap (in-game or active
// RTSS) is above 60 (or 0 = uncapped), the physics follow the frame rate as in the unmodified game instead of running
// at 60 Hz, and the counter turns red so moderators can see it at once. Caps of 60 and below are unaffected.
// The counter scales with the picture's height.
enum { kHudRight = 1 };
static volatile LONG g_hudCorner = 0;                   // 0 = top left, kHudRight = top right
static const char* const kHudCornerNames[2] = { "top-left", "top-right" };   // (an older version's fpspos.txt)
static volatile LONG g_uncappedPhysics = 0;             // Uncapped Physics: 0 Off (60 Hz above 60 FPS), 1 On (native above 60 FPS)
static volatile LONG g_rtssAppliedCap = 0;              // active RTSS cap adopted by SimTick::Frame (0 = none)

// True while the physics follow the frame rate above 60 FPS (switch On and effective cap not in 1..60).
// Used by both SimTick::Frame (passing its resolved cap) and DrawHud so the physics path and the red counter never disagree.
static bool UncappedPhysicsActive(LONG cap = -1) {
    if (InterlockedCompareExchange(&g_uncappedPhysics, 0, 0) == 0) return false;
    if (cap < 0) {
        cap = InterlockedCompareExchange(&g_effectiveFpsCap, 0, 0);
        LONG rtss = InterlockedCompareExchange(&g_rtssAppliedCap, 0, 0);
        if (rtss > 0 && (cap <= 0 || rtss < cap)) cap = rtss;
    }
    return !(cap > 0 && cap <= 60);
}

// The fix's version on the start screen, so a screenshot or video of it shows which version is running. DrawHud writes
// it in the counter's font in the bottom-left corner, as far from the left and bottom edges as the counter's ink is
// from the left and top, only while the start screen's levels are loaded (the title, the game choice and its menus:
// sim_tick.h's FrontEnd() sets g_frontEndNow every frame). Never in a level. The font has the digits, the space and
// A B D E F M O P S T V . for it (hud_font_load.h). The log has the version at start too.
#define FIX_VERSION "1.0.9"
static const char kVersionLine[] = "V" FIX_VERSION;
static volatile LONG g_frontEndNow = 0;                 // 1 while the start screen's levels are loaded (sim_tick.h)

static bool HudFilePath(const char* name, char* path, size_t size) {   // path to a file inside FIX_FOLDER (next to fix.log)
    strcpy_s(path, size, g_logPath);
    char* slash = strrchr(path, '\\');
    if (!slash) return false;
    *(slash + 1) = 0;
    strcat_s(path, size, name);
    return true;
}

static void LoadRtssCap() {                            // (once a second; see g_rtssCapX100)
    static ULONGLONG last = 0;
    ULONGLONG nowMs = GetTickCount64();
    if (last && nowMs - last < 1000) return;
    last = nowMs;
    LONG value = 0;
    wchar_t file[1024] = L"RTSS not in the game";       // (wide and long: RTSS's folder can have any letters and length)
    HMODULE hooks = GetModuleHandleW(L"RTSSHooks64.dll");
    if (hooks) {
        wchar_t folder[1024] = { 0 }, exe[1024] = { 0 };
        DWORD nf = GetModuleFileNameW(hooks, folder, 1024), ne = GetModuleFileNameW(nullptr, exe, 1024);
        wchar_t* slash = nf && nf < 1024 ? wcsrchr(folder, L'\\') : nullptr;
        const wchar_t* exeName = ne && ne < 1024 && wcsrchr(exe, L'\\') ? wcsrchr(exe, L'\\') + 1 : nullptr;
        if (slash && exeName) {
            *(slash + 1) = 0;
            if (_snwprintf_s(file, _TRUNCATE, L"%sProfiles\\%s.cfg", folder, exeName) >= 0) {
                if (GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES) _snwprintf_s(file, _TRUNCATE, L"%sProfiles\\Global", folder);
                UINT limit = GetPrivateProfileIntW(L"Framerate", L"Limit", 0, file);
                UINT denominator = GetPrivateProfileIntW(L"Framerate", L"LimitDenominator", 1, file);
                if (denominator == 0) denominator = 1;
                value = (LONG)(((ULONGLONG)limit * 100ULL) / denominator);
            }
        }
    }
    static LONG told = -1;
    if (value != told) {
        told = value;
        char shown[1024 * 3] = "";
        WideCharToMultiByte(CP_UTF8, 0, file, -1, shown, sizeof(shown), nullptr, nullptr);
        Log("rtss: frame limit %ld.%02ld fps (%s)", value / 100, value % 100, shown);
    }
    InterlockedExchange(&g_rtssCapX100, value);
}

static void PresentPacing(UINT& interval, UINT rawInterval) {
    LoadRtssCap();                                     // poll RTSS frame limit so even-timing recognizes external caps
    int refresh = GetRefreshHz();
    if (rawInterval >= 2 && refresh > 0)
        g_stickyCapFps = refresh / (int)rawInterval;
    // MAX FPS applies live: the cap follows the in-menu selection (g_menuFpsValue,
    // key 3) the moment it changes, including 0 = uncapped. The engine's own apply
    // flow (confirmation dialog) and its stored interval cannot represent "0", so a
    // live follow is the only deterministic behavior.
    int capFps = 0;
    SaveLastMenuFps();
    int menu = GetMenuSelectedFps();
    if (menu >= 0) capFps = menu;                      // 0 = uncapped (menu)
    else if (g_stickyCapFps > 0) capFps = g_stickyCapFps;   // menu not readable yet
    // Nothing known (the remembered selection's file is there and cannot be read):
    // interval 1 is the engine asking for one frame per refresh, so cap there instead
    // of leaving it to vsync, which loses a whole refresh on every late frame.
    else if (rawInterval == 1 && refresh > 0) capFps = refresh;
    InterlockedExchange(&g_effectiveFpsCap,capFps);
    interval = (rawInterval <= 1) ? rawInterval : 1;
    if ((g_presentTick % 240) == 0) LogMenuState();
    // While a load runs above a 60 cap (uncapped too), each of its frames takes one 1/60 s step (sim_tick.h), so the
    // frames are limited to 60 and the loading screen keeps its speed; the cap itself stays the selected one.
    int limitFps = capFps;
    if ((capFps <= 0 || capFps > 60) && SimTick::LoadHold60()) {
        limitFps = 60;
        static bool toldHold = false;
        if (!toldHold) { toldHold = true; Log("pacing: a load above 60 FPS runs at 60 FPS (its steps' rate), then the cap again"); }
    }
    // A cap that is a whole fraction of the refresh rate (within 1, as below): n refreshes per picture (BeatPace).
    int beatN = 0;
    if (limitFps > 0 && refresh > 0 && limitFps < refresh - 1)
        for (int k = 2; k <= 32 && !beatN; k++)
            if (refresh - k * limitFps <= 1 && k * limitFps - refresh <= 1) beatN = k;
    // (a cap of 20..60 at the refresh rate: the beat is measured too, its period sets the game's steps, PictureUnits)
    const bool atRefresh = limitFps > 0 && refresh > 0 && limitFps - refresh <= 1 && refresh - limitFps <= 1;
    VblankClock::Want(beatN > 0 || (atRefresh && (limitFps <= 60 || g_vsyncForcedOff)), refresh);
    // (stored once, as the pacing returns: the main thread reads it at its frame start while this, on the render
    // thread, may wait up to a picture's time for the beat)
    struct PicturesOut { LONG n = 0; ~PicturesOut() { InterlockedExchange(&g_pictureRefreshes, n); } } pictures;
    if (limitFps > 0) {
        // A cap at the monitor's refresh rate (within 1: Windows reports a 59.94 Hz mode as 59): one picture per
        // refresh, paced by the monitor (vsync, interval 1) as in the unmodified game, while the game keeps up. The
        // QPC limiter's clock never matches the monitor's exactly (a "60 Hz" monitor runs at 59.95 or 60.01), so
        // pacing with it drifts against the refresh: in a window, every few seconds a picture is shown twice and the
        // next one skipped (a periodic stutter that RTSS cannot see, as it times the presents); in exclusive
        // fullscreen the tear line stands almost still and drifts, tearing through a whole level when mid-screen.
        // While the game cannot keep up, vsync would hold every late frame to the next refresh and cost frame rate
        // (a heavy level at 144 on a 144 Hz monitor: 97 -> 77 FPS), so then the QPC limiter paces as for any other
        // cap. Behind = the average gap between presents over 1.2 refreshes (single gaps swing up to two refreshes
        // under vsync while the game keeps up, so each counts as at most two). Back to vsync after 2 s of frames that
        // came early (the limiter waited at least a tenth of a refresh); 4, 8, 16 s when it fell behind again within
        // 10 s of going back (a game at the edge does not switch back and forth). Presents coming faster than the
        // refresh under vsync (vsync forced off outside the game, as a graphics driver's panel does with "Off" and with
        // "Fast", in a window always: there the flip model's presents are not held to the refresh at all, or the refresh
        // rate read wrong) would leave the game uncapped. Counted as presents per second: two seconds in a row over 1.02
        // x the refresh + 3, more than vsync ever lets through (an average of the gaps fell for the few presents that
        // come back to back after a short freeze and left the QPC limiter on for good, whose drift is the 60 Hz
        // stutter; per half second over 1.1 x missed a game that made 144-164 a second at 144 Hz in a window: 385
        // pictures never shown in 20 s); a hidden or minimized window's presents are not counted. Then the monitor's beat paces every refresh (BeatPace with
        // n = 1, interval 1): each picture lands on its own refresh as under vsync, in a window and under Fast Sync
        // alike (in exclusive fullscreen with a true "Off" the tear line stands still), and a mistaken finding costs
        // nothing; the QPC limiter only while the beat is not usable. Until it is found the QPC limiter stands at 1.5 x
        // the refresh as a ceiling, used only once presents run 5 ahead of the refresh (a quick frame after a late one
        // under working vsync is never held back).
        static int lastLogged = -1;
        if (capFps > 0 && capFps != lastLogged) {
            Log(atRefresh ? "pacing: %d fps cap = the refresh rate, paced by vsync while the game keeps up (raw interval %u)"
                          : "pacing: %d fps cap (QPC limiter, raw interval %u)", capFps, rawInterval);
            lastLogged = capFps;
        }
        if (atRefresh) {
            static bool vsyncOn = true;
            static int early = 0, falls = 0, told = 0, seenRefresh = 0, counted = 0, fastSeconds = 0;
            static LONGLONG prev = 0, vsyncSince = 0, countFrom = 0;
            static double avgMs = 0.0;
            if (refresh != seenRefresh) {
                seenRefresh = refresh;
                vsyncOn = true;
                g_vsyncForcedOff = false;
                avgMs = 0.0;
                countFrom = 0;
                fastSeconds = 0;
            }
            LARGE_INTEGER now, freq;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            const double periodMs = 1000.0 / (double)refresh;
            const double gapMs = prev ? (double)(now.QuadPart - prev) * 1000.0 / (double)freq.QuadPart : periodMs;
            const LONGLONG last = prev;
            prev = now.QuadPart;
            bool overPace = false;                     // (presents already 5 ahead of the refresh in this second)
            if (vsyncOn) {
                if (avgMs <= 0.0) avgMs = periodMs;
                avgMs = avgMs * 0.95 + (gapMs < 2.0 * periodMs ? gapMs : 2.0 * periodMs) * 0.05;
                if (InterlockedCompareExchange(&g_presentOccluded, 0, 0) || (g_gameWindow && IsIconic(g_gameWindow))) {
                    countFrom = 0;                     // (a hidden or minimized window's presents come back at once)
                    fastSeconds = 0;
                }
                bool forcedOff = false;
                if (!countFrom) {
                    countFrom = now.QuadPart;
                    counted = 0;
                } else {
                    counted++;
                    const double span = (double)(now.QuadPart - countFrom) / (double)freq.QuadPart;
                    overPace = (double)counted > span * (double)refresh + 4.0;
                    if (span >= 1.0) {
                        fastSeconds = (double)counted > 1.02 * span * (double)refresh + 3.0 ? fastSeconds + 1 : 0;
                        forcedOff = fastSeconds >= 2;
                        if (forcedOff && told < 20) {
                            told++;
                            Log("pacing: presents faster than the refresh under vsync (%.1f a second): vsync is off outside "
                                "the game (the graphics driver's panel?) -> the monitor's beat paces every refresh",
                                (double)counted / span);
                        }
                        countFrom = now.QuadPart;
                        counted = 0;
                    }
                }
                if (forcedOff) {
                    vsyncOn = false;
                    g_vsyncForcedOff = true;
                    countFrom = 0;
                    fastSeconds = 0;
                    g_beatTarget = 0;                  // (the beat's schedule starts at this present)
                    g_capNextQpc = 0;
                } else if (avgMs > 1.2 * periodMs) {
                    vsyncOn = false;
                    early = 0;
                    countFrom = 0;
                    fastSeconds = 0;
                    const bool quick = vsyncSince && (double)(now.QuadPart - vsyncSince) < 10.0 * (double)freq.QuadPart;
                    falls = quick ? (falls < 4 ? falls + 1 : 4) : 1;
                    // (the limiter's next slot one cap period after the last present: no burst on the switch)
                    g_capNextQpc = last ? last + freq.QuadPart / limitFps : 0;
                    g_capScheduleFps = limitFps;
                    if (told < 20) { told++; Log("pacing: behind the monitor (average %.2f ms) -> QPC limiter", avgMs); }
                }
            }
            if (g_vsyncForcedOff) {
                if (BeatPace(1, limitFps)) {
                    interval = 1;
                    pictures.n = 1;
                } else {
                    QpcLimitTo(limitFps);
                    interval = 0;
                }
                return;
            }
            if (vsyncOn) {
                if (overPace) QpcLimitTo(refresh + refresh / 2);   // (the ceiling, only once presents run ahead)
                interval = 1;
                pictures.n = 1;
                return;
            }
            early = QpcLimitTo(limitFps) >= 0.1 * periodMs ? early + 1 : 0;
            if (early >= refresh * (1 << falls)) {
                vsyncOn = true;
                avgMs = periodMs;
                vsyncSince = now.QuadPart;
                prev = 0;                              // (the next gap is one under vsync)
                if (told < 20) { told++; Log("pacing: keeping up again -> vsync"); }
                interval = 1;
                pictures.n = 1;
                return;
            }
            interval = 0;
            return;
        }
        const bool beatOn = beatN > 0 && BeatPace(beatN, limitFps);
        static bool beatWas = false;
        static int beatTold = 0;
        if (beatOn != beatWas && beatTold < 40 && (beatOn || beatN > 0)) {
            beatTold++;
            if (beatOn) Log("pacing: %d fps = every %d-th refresh, paced by the monitor's beat", limitFps, beatN);
            else Log("pacing: %d fps paced by the QPC limiter (the monitor's beat not usable)", limitFps);
        }
        beatWas = beatOn;
        if (beatOn) {
            interval = 1;
            pictures.n = beatN;
            return;
        }
        QpcLimitTo(limitFps);
        // Vsync only suits a cap that is a whole fraction of the refresh rate. Above the refresh rate (or at other
        // caps), a frame that barely misses vblank stalls for an extra refresh on top of the QPC wait, so let the
        // QPC limiter pace alone with interval 0.
        const bool limiterAlone = refresh > 0 && (limitFps >= refresh || beatN == 0);
        interval = limiterAlone ? 0 : 1;
    } else if (menu == 0) {
        // explicit uncapped: present without vblank sync so the engine can exceed
        // the display rate (the engine maps "0" to interval 1 internally)
        interval = 0;
    }
}


// ---------------- custom in-game MAX FPS menu list ----------------
// The options builder (exe+0x3330a0) populates the MAX FPS spinner by calling exe+0x17dc30 in a loop over
// refresh/divisor >= 30 (exe+0x3330fd..0x333132), then sorting ascending (exe+0x33317f). On 60/75 Hz displays
// that loop executes only twice, so pushing one value per call would truncate the list. Instead, both call
// sites (exe+0x333114 and exe+0x333146, guarded by E8 target verification) are redirected to OptListAddHandler,
// which inserts the entire g_menuFps[] list on the first call and ignores subsequent iterations.
// The list itself is the MAX FPS choices line of FIX_FOLDER\settings.txt (LoadSettings, below): the values the MAX FPS
// option offers (e.g. "30, 60" = only those two). Accepted: 0 (Unlimited) and 30 .. 2000, the same range as
// maxfps_last.txt; anything else is skipped and logged. No accepted value: the default list below.
typedef void (*PFN_OptListAdd)(void* vec, int* first, int* last);
static PFN_OptListAdd g_origOptListAdd = nullptr;
static const int kDefaultMenuFps[] = { 0, 30, 60, 75, 90, 100, 120, 144, 160, 165, 180, 200, 240, 280, 300, 360,
                                       480, 500, 540, 600, 720 };
static const int kMenuFpsMaxCount = 32;                // (LogMenuState prints up to 32)
static int g_menuFps[kMenuFpsMaxCount] = { 0 };
static int g_menuFpsCount = 0;

static bool IsInMenuFpsList(int v) {
    for (int i = 0; i < g_menuFpsCount; i++)
        if (g_menuFps[i] == v) return true;
    return false;
}

static void UseDefaultMenuFps() {
    g_menuFpsCount = (int)(sizeof(kDefaultMenuFps) / sizeof(kDefaultMenuFps[0]));
    for (int i = 0; i < g_menuFpsCount; i++) g_menuFps[i] = kDefaultMenuFps[i];
}

// ---------------- the player's settings: FIX_FOLDER\settings.txt ----------------
// One file, read once, at the game's start (DllMain, before LoadLastMenuFps). The fix never writes it while it runs and
// no menu row changes it, so no setting can change by accident during a run; an edit while the game runs takes effect
// at the next start. Lines are "name = value", '#' or ';' starts a comment, names ignore case, spaces and '_'. A line
// that is missing or not understood keeps its default, and the log says so:
//   Uncapped Physics = Off | On          (only On turns it on: g_uncappedPhysics)
//   FPS Counter      = Left | Right      (the top corner: g_hudCorner)
//   MAX FPS choices  = 0, 30, 60, ...    (the MAX FPS option's values, see above)
// No file: the fix writes one, with the defaults or, after an older version, with the values of that version's files
// (physics.txt, fpspos.txt, maxfps_list.txt, read as it read them), and then removes those files.
struct FpsChoices { int vals[kMenuFpsMaxCount]; int count, skipped; };

static void AddFpsChoices(FpsChoices& c, char* text) {   // numbers separated by commas or spaces
    char* next = nullptr;
    for (char* tok = strtok_s(text, ", \t\r\n", &next); tok; tok = strtok_s(nullptr, ", \t\r\n", &next)) {
        char* end = nullptr;
        long v = strtol(tok, &end, 10);
        if (end == tok || *end != 0 || !(v == 0 || (v >= 30 && v <= 2000))) { c.skipped++; continue; }
        bool dup = false;
        for (int i = 0; i < c.count; i++) dup = dup || c.vals[i] == (int)v;
        if (dup) continue;
        if (c.count == kMenuFpsMaxCount) { c.skipped++; continue; }
        c.vals[c.count++] = (int)v;
    }
}

static void UseFpsChoices(FpsChoices& c, const char* from) {
    if (c.skipped) Log("settings: %d MAX FPS choices in %s skipped (not 0 or 30 .. 2000, or past 32 values)", c.skipped, from);
    if (c.count == 0) { Log("settings: %s has no MAX FPS choice the fix takes: the default list", from); return; }
    for (int i = 1; i < c.count; i++)                   // (rising, 0 = Unlimited first: the builder sorts it so too)
        for (int j = i; j > 0 && c.vals[j - 1] > c.vals[j]; j--) { int t = c.vals[j]; c.vals[j] = c.vals[j - 1]; c.vals[j - 1] = t; }
    for (int i = 0; i < c.count; i++) g_menuFps[i] = c.vals[i];
    g_menuFpsCount = c.count;
}

static char* TrimSetting(char* s) {                     // (no blanks at either end)
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static bool IsSettingName(const char* s, const char* name) {   // name: lower case, no spaces or '_'
    for (; *s; s++) {
        if (*s == ' ' || *s == '\t' || *s == '_') continue;
        char ch = (*s >= 'A' && *s <= 'Z') ? (char)(*s + 32) : *s;
        if (ch != *name++) return false;
    }
    return *name == 0;
}

static bool WriteSettings(const char* path, LONG uncapped, LONG corner) {
    char text[2048];
    int n = sprintf_s(text,
        "# Unofficial PC Patch settings. The fix reads this file once, when the game starts:\r\n"
        "# close the game before you change it. Delete this file to get the defaults back.\r\n"
        "\r\n"
        "# Off or On (Off by default). When On, above 60 FPS the physics follow the frame rate, as in the\r\n"
        "# unmodified game, and the FPS counter turns red while it is in effect. Caps of 60 and below are not affected.\r\n"
        "Uncapped Physics = %s\r\n"
        "\r\n"
        "# Left or Right (Left by default): the top corner the FPS counter sits in. The counter is always shown.\r\n"
        "FPS Counter = %s\r\n"
        "\r\n"
        "# The choices of MAX FPS in the game's Graphics Options, separated by commas (the menu shows them from low\r\n"
        "# to high): 0 = Unlimited, or any number from 30 to 2000, up to 32 values. Example: 30, 60\r\n"
        "MAX FPS choices = ",
        uncapped ? "On" : "Off", corner == kHudRight ? "Right" : "Left");
    for (int i = 0; n > 0 && i < g_menuFpsCount; i++) {
        int k = sprintf_s(text + n, sizeof(text) - n, i ? ", %d" : "%d", g_menuFps[i]);
        n = k > 0 ? n + k : -1;
    }
    if (n < 0 || sprintf_s(text + n, sizeof(text) - n, "\r\n") < 0) return false;
    return FixWriteWhole(path, text, strlen(text));
}

// Called once from DllMain, before LoadLastMenuFps.
static void LoadSettings() {
    UseDefaultMenuFps();
    LONG uncapped = 0, corner = 0;
    char path[MAX_PATH];
    if (!HudFilePath("settings.txt", path, sizeof(path))) return;
    FILE* f = FixOpen(path, L"r");
    if (f) {
        bool seenPhysics = false, seenCounter = false, seenList = false;
        FpsChoices list = {};
        char line[1024];
        int number = 0;
        while (fgets(line, sizeof(line), f)) {
            number++;
            char* cut = strpbrk(line, "#;");            // (a comment to the line's end)
            if (cut) *cut = 0;
            char* eq = strchr(line, '=');
            if (!eq) {
                if (*TrimSetting(line)) Log("settings: line %d of settings.txt is not \"name = value\", skipped", number);
                continue;
            }
            *eq = 0;
            char* value = TrimSetting(eq + 1);
            if (IsSettingName(line, "uncappedphysics")) {
                seenPhysics = true;
                if (_stricmp(value, "on") == 0) uncapped = 1;
                else if (_stricmp(value, "off") != 0) Log("settings: Uncapped Physics = \"%.40s\" is not Off or On: Off", value);
            } else if (IsSettingName(line, "fpscounter")) {
                seenCounter = true;
                if (_stricmp(value, "right") == 0) corner = kHudRight;
                else if (_stricmp(value, "left") != 0) Log("settings: FPS Counter = \"%.40s\" is not Left or Right: Left", value);
            } else if (IsSettingName(line, "maxfpschoices")) {
                seenList = true;
                AddFpsChoices(list, value);
            } else {
                Log("settings: line %d of settings.txt names no setting of the fix (\"%.40s\"), skipped", number, TrimSetting(line));
            }
        }
        fclose(f);
        if (seenList) UseFpsChoices(list, "settings.txt");
        if (!seenPhysics) Log("settings: settings.txt has no Uncapped Physics line: Off");
        if (!seenCounter) Log("settings: settings.txt has no FPS Counter line: Left");
        if (!seenList) Log("settings: settings.txt has no MAX FPS choices line: the default list");
    } else if (FixAttributes(path) != INVALID_FILE_ATTRIBUTES) {
        Log("settings: settings.txt can't be read: the defaults");
    } else {
        static const char* const kOld[3] = { "physics.txt", "fpspos.txt", "maxfps_list.txt" };
        char oldPath[3][MAX_PATH];
        bool old[3];
        for (int i = 0; i < 3; i++)
            old[i] = HudFilePath(kOld[i], oldPath[i], MAX_PATH) && FixAttributes(oldPath[i]) != INVALID_FILE_ATTRIBUTES;
        if (old[0] && (f = FixOpen(oldPath[0], L"r")) != nullptr) {   // (only exact "uncapped" + trailing blanks = On)
            char buf[64] = { 0 };
            size_t n = fread(buf, 1, sizeof(buf), f);
            fclose(f);
            if (n < sizeof(buf)) {
                while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\t' || buf[n - 1] == '\r' || buf[n - 1] == '\n')) n--;
                if (n == 8 && memcmp(buf, "uncapped", 8) == 0) uncapped = 1;
            }
        }
        if (old[1] && (f = FixOpen(oldPath[1], L"r")) != nullptr) {   // ("top-right" = right, anything else left)
            char word[32] = { 0 };
            if (fscanf_s(f, "%31s", word, (unsigned)sizeof(word)) == 1 && _stricmp(word, kHudCornerNames[kHudRight]) == 0)
                corner = kHudRight;
            fclose(f);
        }
        if (old[2] && (f = FixOpen(oldPath[2], L"r")) != nullptr) {   // (numbers on any line, '#' or ';' comments)
            FpsChoices list = {};
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                char* cut = strpbrk(line, "#;");
                if (cut) *cut = 0;
                AddFpsChoices(list, line);
            }
            fclose(f);
            UseFpsChoices(list, "maxfps_list.txt");
        }
        if (WriteSettings(path, uncapped, corner)) {
            int removed = 0;
            for (int i = 0; i < 3; i++)
                if (old[i] && FixDelete(oldPath[i])) removed++;
            if (old[0] || old[1] || old[2])
                Log("settings: settings.txt written with the older version's settings (%d of its files removed)", removed);
            else
                Log("settings: no settings.txt, written with the defaults");
        } else {
            Log("settings: settings.txt can't be written");
        }
    }
    InterlockedExchange(&g_uncappedPhysics, uncapped);
    InterlockedExchange(&g_hudCorner, corner);
    char text[256] = { 0 };
    for (int i = 0; i < g_menuFpsCount; i++) {
        char t[16];
        sprintf_s(t, i ? " %d" : "%d", g_menuFps[i]);
        strcat_s(text, t);
    }
    Log("settings: Uncapped Physics %s, FPS Counter %s, MAX FPS choices %s", uncapped ? "On" : "Off",
        corner == kHudRight ? "Right" : "Left", text);
}

// Called once from DllMain right after LoadLastMenuFps: a remembered cap the list no longer has becomes the list's
// highest value at or below it (0 = Unlimited counts as above every number), else its lowest. So the menu always opens
// on one of its own values and the cap is never higher than the one remembered.
static void FitRememberedFpsToList() {
    LONG v = InterlockedCompareExchange(&g_menuFpsValue, 0, 0);
    if (v < 0 || g_menuFpsCount <= 0 || IsInMenuFpsList((int)v)) return;
    const long long top = 0x7fffffffLL;
    long long want = v == 0 ? top : v;
    int below = -1, lowest = -1;
    for (int i = 0; i < g_menuFpsCount; i++) {
        long long x = g_menuFps[i] == 0 ? top : g_menuFps[i];
        if (x <= want && (below < 0 || x > (g_menuFps[below] == 0 ? top : g_menuFps[below]))) below = i;
        if (lowest < 0 || x < (g_menuFps[lowest] == 0 ? top : g_menuFps[lowest])) lowest = i;
    }
    int fit = g_menuFps[below >= 0 ? below : lowest];
    InterlockedExchange(&g_menuFpsValue, fit);
    Log("max fps list: the remembered MAX FPS %ld is not in the list -> %d (0 = Unlimited)", v, fit);
}

extern "C" void OptListAddHandler(void* vec, int* first, int* last) {
    if (!g_origOptListAdd) return;
    (void)first; (void)last;
    g_optVec = vec;
    static LONG calls = 0;                             // the builder's calls in this (re)build
    if (*(volatile int*)vec != 0) { calls++; return; } // built already in this (re)build
    if (calls) Log("max fps list: the build before this one had %d calls of the builder", (int)calls);
    calls = 1;
    for (int i = 0; i < g_menuFpsCount; i++) {
        int v = g_menuFps[i];
        g_origOptListAdd(vec, &v, &v + 1);
    }
    Log("max fps list: %d values put in at the builder's first call (the list now has %d)",
        g_menuFpsCount, *(volatile int*)vec);
}

static void LogMenuState() {
    if (!g_optVec) return;
    __try {
        int field = *(int*)((BYTE*)g_optVec + 0x40);
        static int lastField = -1;
        if (field == lastField) return;
        lastField = field;
        int refresh = GetRefreshHz();
        int count = *(int*)g_optVec;
        int cursor = *(int*)((BYTE*)g_optVec + 0x18);
        char vals[220] = { 0 };
        if (count >= 0 && count <= 32) {
            void* arr = *(void**)((BYTE*)g_optVec + 0x10);
            if (arr) {
                int* a = (int*)arr;
                for (int i = 0; i < count && i < 32; i++) {
                    char t[16];
                    sprintf_s(t, "%d ", a[i]);
                    strcat_s(vals, t);
                }
            }
        } else {
            count = -1;
        }
        Log("maxfps ui: sync_interval=%d -> %d fps | mgr=%d | count=%d cursor=%d list=[%s]",
            field, field ? refresh / field : 0, (int)g_menuFpsValue, count, cursor, vals);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_optVec = nullptr;
    }
}

static bool InstallMenuValueHook() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || !(Exe::steam || Exe::xbox)) return false;
    BYTE* origAdd = base + 0x17dc30;
    BYTE* sites[2] = { base + 0x333114, base + 0x333146 };
    int siteCount = 2;
    if (Exe::xbox) {
        // (the Xbox build has one call site: the add after the loop added nothing, which ApplyFpsListFix ensures;
        // it pushes the one value at [rdx], which the handler's (vec, &v, &v + 1) calls also provide)
        static const BYTE xcall[5] = { 0xE8, 0x9B, 0x24, 0xF1, 0xFF };   // exe+0x25de40: call exe+0x1702e0
        sites[0] = base + 0x25de40;
        origAdd = base + 0x1702e0;
        siteCount = 1;
        if (Exe::Rva(0x333146) != 0x25de40 || memcmp(sites[0], xcall, sizeof(xcall)) != 0) {
            Log("menu hook (Xbox build): the builder's add call is not as expected, off");
            return false;
        }
    }
    for (int k = 0; k < siteCount; k++) {
        if (sites[k][0] != 0xE8) { Log("menu hook: site %d bad opcode 0x%02x", k, sites[k][0]); return false; }
        INT32 rel = *(INT32*)(sites[k] + 1);
        if (sites[k] + 5 + rel != origAdd) { Log("menu hook: site %d target mismatch", k); return false; }
    }
    // stub must be within +-2GB of the exe: allocate near it
    BYTE* stub = nullptr;
    for (INT64 delta = 0x1000000; delta < 0x70000000 && !stub; delta += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("menu hook: no stub allocation"); return false; }
    // mov rax, imm64 ; jmp rax
    stub[0] = 0x48; stub[1] = 0xB8;
    *(UINT64*)(stub + 2) = (UINT64)&OptListAddHandler;
    stub[10] = 0xFF; stub[11] = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), stub, 12);
    g_origOptListAdd = (PFN_OptListAdd)origAdd;         // (set before a site leads to the handler, which calls it)
    DWORD old = 0;
    for (int k = 0; k < siteCount; k++) {
        if (!VirtualProtect(sites[k], 5, PAGE_EXECUTE_READWRITE, &old)) continue;
        INT64 target = (INT64)(stub - (sites[k] + 5));
        if (target > 0x7fffffffLL || target < (-0x7fffffffLL - 1)) { Log("menu hook: site %d out of range", k); VirtualProtect(sites[k], 5, old, &old); continue; }
        *(INT32*)(sites[k] + 1) = (INT32)target;
        VirtualProtect(sites[k], 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), sites[k], 5);
    }
    Log("menu hook installed: MAX FPS list = %d values (settings.txt)", g_menuFpsCount);
    return true;
}

static volatile LONG g_menuPatchStarted = 0;

// ---------------- swap chain and factory hooks via MinHook detours ----------------
// Rather than wrapping COM objects or patching DXGI's shared vtables (which breaks overlay hook chains such as RTSS,
// Steam and OBS), this proxy detours DXGI's own method entry points via MinHook v1.3.4 (third_party\minhook) so
// external hooks chain cleanly. Because the detours intercept all swap chains in the process, the fix's work is filtered
// to g_gameSc (the first swap chain created), and thread-local reentrancy guards pass nested DXGI calls
// (e.g., Present -> Present1, CreateSwapChain -> CreateSwapChainForHwnd) straight through.
#include "third_party/minhook/include/MinHook.h"
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetBuffer)(IDXGISwapChain*, UINT, REFIID, void**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetFullscreenState)(IDXGISwapChain*, BOOL, IDXGIOutput*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeTarget)(IDXGISwapChain*, const DXGI_MODE_DESC*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers1)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
static PFN_Present g_realPresent = nullptr;             // (MinHook's trampolines: the next in the chain, DXGI's own last)
static PFN_Present1 g_realPresent1 = nullptr;
static PFN_GetBuffer g_realGetBuffer = nullptr;
static PFN_SetFullscreenState g_realSetFullscreenState = nullptr;
static PFN_ResizeBuffers g_realResizeBuffers = nullptr;
static PFN_ResizeTarget g_realResizeTarget = nullptr;
static PFN_ResizeBuffers1 g_realResizeBuffers1 = nullptr;
static void* volatile g_gameSc = nullptr;               // the game's swap chain (compared with, never called through)
static thread_local int t_inPresent = 0;                // (DXGI's inner calls: straight through)
static thread_local int t_inResize = 0;
static thread_local bool t_counterDrawn = false;        // (this present's counter is on the picture already: CounterFirst)

static bool IsGameSwapChain(void* sc) { return sc && sc == g_gameSc; }

// The game's swap chain in the flip model. The game makes an old blt-model swap chain (DISCARD, 1 buffer in a window).
// Windows turns it into a flip chain behind the game's back, and on that one a present with vsync blocked about two
// refreshes on every second picture and not at all on the next: the game's frames started in pairs (1 ms apart, then
// 13 ms). Every picture still got its own refresh, but above 60 the motion follows each frame's start time, so the
// pictures moved unevenly (a tester's report at 165 Hz; measured on a 144 Hz monitor: motion off by more than a quarter
// refresh in every picture at 144 FPS borderless, in none with the flip model, at every cap and window mode tried).
// So the fix makes the game's swap chain in the flip model itself: FLIP_DISCARD, 2 buffers, and the tearing flag where
// Windows has it, so a present with interval 0 outside exclusive fullscreen (uncapped, a cap that is no whole fraction
// of the refresh rate, VSync off) tears as the game's own swap chain did, instead of waiting for the compositor.
// ResizeBuffers keeps both. A format the flip model cannot take, or multisampling, keeps the game's own swap chain, and
// so does a flip-model swap chain that cannot be made (the log says so).
static UINT g_flipBuffers = 0;                  // 2 once the game's swap chain is made in the flip model, else 0
static UINT g_flipFlags = 0;                    // the flags it was made with (ResizeBuffers keeps the tearing flag)
static bool g_flipTearing = false;              // the swap chain has the tearing flag
static volatile LONG g_flipExclusive = 0;       // 1 in exclusive fullscreen (a present there takes no tearing flag)
static const UINT kFlipBuffers = 2;

static bool FlipFormatOk(DXGI_FORMAT f, UINT samples) {
    return samples == 1 && (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
                            f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R10G10B10A2_UNORM);
}

static bool TearingSupported(IUnknown* factory) {
    BOOL tearing = FALSE;
    IDXGIFactory5* f5 = nullptr;
    if (factory && SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), (void**)&f5)) && f5) {
        if (FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) tearing = FALSE;
        f5->Release();
    }
    return tearing != FALSE;
}

// (a present: the tearing flag for interval 0 outside exclusive fullscreen)
static UINT FlipPresentFlags(UINT interval, UINT flags) {
    if (g_flipBuffers && g_flipTearing && interval == 0 && !(flags & DXGI_PRESENT_TEST) &&
        !InterlockedCompareExchange(&g_flipExclusive, 0, 0))
        flags |= DXGI_PRESENT_ALLOW_TEARING;
    return flags;
}

// A detour made and switched on (MinHook started the first time), or a line in the log saying why not. The
// trampoline is written to *original by MH_CreateHook before the detour is switched on.
static SRWLOCK g_detourLock = SRWLOCK_INIT;
static int g_minHookState = 0;                          // 0 not started, 1 ready, -1 failed
static bool DetourOn(void* target, void* detour, void** original, const char* name) {
    if (!target) return false;
    AcquireSRWLockExclusive(&g_detourLock);
    bool ok = *original != nullptr;                     // (made before)
    if (!ok) {
        if (g_minHookState == 0) {
            MH_STATUS s = MH_Initialize();
            g_minHookState = (s == MH_OK || s == MH_ERROR_ALREADY_INITIALIZED) ? 1 : -1;
            if (g_minHookState < 0) Log("detours: MH_Initialize failed: %s", MH_StatusToString(s));
        }
        if (g_minHookState > 0) {
            MH_STATUS s = MH_CreateHook(target, detour, original);
            if (s == MH_OK) s = MH_EnableHook(target);
            ok = s == MH_OK;
            if (ok) Log("detour: %s (code at %p)", name, target);
            else { Log("detour: %s at %p FAILED: %s", name, target, MH_StatusToString(s)); *original = nullptr; }
        }
    }
    ReleaseSRWLockExclusive(&g_detourLock);
    return ok;
}

static HRESULT STDMETHODCALLTYPE DetourResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* mode) {
    if (!IsGameSwapChain(sc) || t_inResize) return g_realResizeTarget(sc, mode);
    DXGI_MODE_DESC m = {};
    if (mode) {
        int hz = GetMaxRefreshForMode(mode->Width, mode->Height);
        m = *mode;
        if (hz > 0) {
            Log("ResizeTarget: %ux%u %u/%u Hz -> fixed to %d Hz",
                mode->Width, mode->Height, mode->RefreshRate.Numerator, mode->RefreshRate.Denominator, hz);
            m.RefreshRate.Numerator = (UINT)hz;
            m.RefreshRate.Denominator = 1;
        }
        mode = &m;
    }
    t_inResize++;
    HRESULT hr = g_realResizeTarget(sc, mode);
    t_inResize--;
    g_refreshHz = 0;                                    // (the mode changed: read again)
    return hr;
}

static HRESULT STDMETHODCALLTYPE DetourSetFullscreenState(IDXGISwapChain* sc, BOOL fullscreen, IDXGIOutput* target) {
    if (!IsGameSwapChain(sc)) return g_realSetFullscreenState(sc, fullscreen, target);
    Log("SetFullscreenState(%d)", fullscreen ? 1 : 0);
    HRESULT hr = g_realSetFullscreenState(sc, fullscreen, target);
    BOOL now = FALSE;
    if (SUCCEEDED(sc->GetFullscreenState(&now, nullptr))) InterlockedExchange(&g_flipExclusive, now ? 1 : 0);
    g_refreshHz = 0;                                    // (into or out of fullscreen: the monitor's rate can change)
    return hr;
}

// (the counter of the STAT line: back-buffer asks by the game, not by the fix or DXGI itself)
static HRESULT STDMETHODCALLTYPE DetourGetBuffer(IDXGISwapChain* sc, UINT idx, REFIID riid, void** out) {
    if (IsGameSwapChain(sc)) {
        HMODULE hm = nullptr;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)_ReturnAddress(), &hm) || (hm != g_selfModule && hm != g_real))
            g_getBufferGame++;
    }
    return g_realGetBuffer(sc, idx, riid, out);
}

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// Everything the counter holds (the back buffers' views first: ResizeBuffers needs them gone).
static void ReleaseHud() {
    for (int i = 0; i < g_targetCount; i++) {
        SafeRelease(g_targets[i].view);
        SafeRelease(g_targets[i].tex);
    }
    g_targetCount = 0;
    SafeRelease(g_fontView);
    SafeRelease(g_fontViewRed);
    g_fontBuiltScale = 0.0f;
    SafeRelease(g_hudDepth);
    SafeRelease(g_hudRaster);
    SafeRelease(g_hudBlend);
    SafeRelease(g_hudSampler);
    SafeRelease(g_hudVB);
    SafeRelease(g_hudLayout);
    SafeRelease(g_hudPS);
    SafeRelease(g_hudVS);
    SafeRelease(g_hudCtx);
    SafeRelease(g_hudDev);
    g_hudReady = false;
}

// The game's pipeline states that the counter's draw sets, saved and put back (the references the Get* calls take
// are let go in Restore). Class instances: up to 256 a shader, as ImGui's D3D11 backend keeps.
struct HudStateBackup {
    static const UINT kInst = 256;
    UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11RasterizerState* raster = nullptr;
    ID3D11BlendState* blend = nullptr;
    FLOAT blendFactor[4] = {};
    UINT sampleMask = 0;
    ID3D11DepthStencilState* depth = nullptr;
    UINT stencilRef = 0;
    ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* depthView = nullptr;
    ID3D11ShaderResourceView* psView = nullptr;
    ID3D11SamplerState* psSampler = nullptr;
    ID3D11PixelShader* ps = nullptr;   ID3D11ClassInstance* psInst[kInst] = {}; UINT psInstCount = kInst;
    ID3D11VertexShader* vs = nullptr;  ID3D11ClassInstance* vsInst[kInst] = {}; UINT vsInstCount = kInst;
    ID3D11GeometryShader* gs = nullptr; ID3D11ClassInstance* gsInst[kInst] = {}; UINT gsInstCount = kInst;
    ID3D11HullShader* hs = nullptr;    ID3D11ClassInstance* hsInst[kInst] = {}; UINT hsInstCount = kInst;
    ID3D11DomainShader* ds = nullptr;  ID3D11ClassInstance* dsInst[kInst] = {}; UINT dsInstCount = kInst;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* vb = nullptr; UINT vbStride = 0, vbOffset = 0;

    void Save(ID3D11DeviceContext* c) {
        c->RSGetViewports(&viewportCount, viewports);
        c->RSGetState(&raster);
        c->OMGetBlendState(&blend, blendFactor, &sampleMask);
        c->OMGetDepthStencilState(&depth, &stencilRef);
        c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, &depthView);
        c->PSGetShaderResources(0, 1, &psView);
        c->PSGetSamplers(0, 1, &psSampler);
        c->PSGetShader(&ps, psInst, &psInstCount);
        c->VSGetShader(&vs, vsInst, &vsInstCount);
        c->GSGetShader(&gs, gsInst, &gsInstCount);
        c->HSGetShader(&hs, hsInst, &hsInstCount);
        c->DSGetShader(&ds, dsInst, &dsInstCount);
        c->IAGetPrimitiveTopology(&topology);
        c->IAGetInputLayout(&layout);
        c->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
    }
    template <class T> static void Let(T*& p) { if (p) { p->Release(); p = nullptr; } }
    static void LetAll(ID3D11ClassInstance** a, UINT n) { for (UINT i = 0; i < n; i++) Let(a[i]); }
    void Restore(ID3D11DeviceContext* c) {
        c->RSSetViewports(viewportCount, viewports);
        c->RSSetState(raster);
        c->OMSetBlendState(blend, blendFactor, sampleMask);
        c->OMSetDepthStencilState(depth, stencilRef);
        c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, depthView);
        c->PSSetShaderResources(0, 1, &psView);
        c->PSSetSamplers(0, 1, &psSampler);
        c->PSSetShader(ps, psInst, psInstCount);
        c->VSSetShader(vs, vsInst, vsInstCount);
        c->GSSetShader(gs, gsInst, gsInstCount);
        c->HSSetShader(hs, hsInst, hsInstCount);
        c->DSSetShader(ds, dsInst, dsInstCount);
        c->IASetPrimitiveTopology(topology);
        c->IASetInputLayout(layout);
        c->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
        Let(raster); Let(blend); Let(depth); Let(depthView); Let(psView); Let(psSampler);
        for (ID3D11RenderTargetView*& t : targets) Let(t);
        Let(ps); Let(vs); Let(gs); Let(hs); Let(ds); Let(layout); Let(vb);
        LetAll(psInst, psInstCount); LetAll(vsInst, vsInstCount); LetAll(gsInst, gsInstCount);
        LetAll(hsInst, hsInstCount); LetAll(dsInst, dsInstCount);
    }
};

// The render target view of a back buffer (made once per buffer; the flip model rotates between a few).
static ID3D11RenderTargetView* GetTargetView(ID3D11Texture2D* tex) {
    for (int i = 0; i < g_targetCount; i++)
        if (g_targets[i].tex == tex) return g_targets[i].view;
    if (g_targetCount >= 4) return nullptr;
    ID3D11RenderTargetView* view = nullptr;
    HRESULT hr = g_hudDev->CreateRenderTargetView(tex, nullptr, &view);
    if (FAILED(hr) || !view) {
        static bool logged = false;
        if (!logged) { logged = true; Log("fps counter: no render target view of the back buffer (0x%08x)", hr); }
        return nullptr;
    }
    tex->AddRef();
    g_targets[g_targetCount].tex = tex;
    g_targets[g_targetCount].view = view;
    g_targetCount++;
    return view;
}

// Set IDXGIDevice1 maximum frame latency to 1 (DXGI's default is 3). On the flip model (the fix's swap chain, above)
// the default let vsync queue three pictures: from a frame's start to the screen 47 ms at 60 Hz borderless and 66 in a
// window, against 33 and 50 in the unmodified game; with 1 exactly the unmodified game's. Near the GPU's limit 1 costs
// frame rate (a full-size window in a heavy level at 144 on a GTX 970: 136 FPS instead of 144).
static void ApplyMaxFrameLatency(IDXGIDevice* dxgiDev) {
    static bool applied = false;
    if (applied || !dxgiDev) return;
    int v = 1;
    applied = true;
    if (v >= 1 && v <= 16) {
        IDXGIDevice1* dev1 = nullptr;
        if (SUCCEEDED(dxgiDev->QueryInterface(__uuidof(IDXGIDevice1), (void**)&dev1)) && dev1) {
            UINT old = 0;
            dev1->GetMaximumFrameLatency(&old);
            HRESULT hr = dev1->SetMaximumFrameLatency((UINT)v);
            Log("max frame latency: %u -> %d (hr=0x%08x)", old, v, (unsigned)hr);
            dev1->Release();
        } else {
            Log("max frame latency: IDXGIDevice1 unavailable");
        }
    }
}

static bool InitHud(IDXGISwapChain* sc) {
    g_hudInitTried = true;

    ID3D11Device* dev = nullptr;
    HRESULT hr = sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev);
    if (FAILED(hr) || !dev) { Log("InitHud: GetDevice failed 0x%08x", hr); return false; }
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
        ApplyMaxFrameLatency(dxgiDev);
        dxgiDev->Release();
    }
    g_hudDev = dev;                                             // (GetDevice's reference, kept)
    g_hudDev->GetImmediateContext(&g_hudCtx);
    D3D_FEATURE_LEVEL level = g_hudDev->GetFeatureLevel();

    const D3D11_INPUT_ELEMENT_DESC layout[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    D3D11_BUFFER_DESC vb = {};
    vb.ByteWidth = kHudMaxQuads * 6 * 4 * sizeof(float);
    vb.Usage = D3D11_USAGE_DYNAMIC;
    vb.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;                 // (the atlas is premultiplied)
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                                               D3D11_COLOR_WRITE_ENABLE_BLUE;   // (the back buffer's alpha left as it is)
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC dd = {};                              // (no depth, no stencil)
    if (FAILED(hr = g_hudDev->CreateVertexShader(g_hudVSCode, sizeof(g_hudVSCode), nullptr, &g_hudVS)) ||
        FAILED(hr = g_hudDev->CreatePixelShader(g_hudPSCode, sizeof(g_hudPSCode), nullptr, &g_hudPS)) ||
        FAILED(hr = g_hudDev->CreateInputLayout(layout, 2, g_hudVSCode, sizeof(g_hudVSCode), &g_hudLayout)) ||
        FAILED(hr = g_hudDev->CreateBuffer(&vb, nullptr, &g_hudVB)) ||
        FAILED(hr = g_hudDev->CreateSamplerState(&sd, &g_hudSampler)) ||
        FAILED(hr = g_hudDev->CreateBlendState(&bd, &g_hudBlend)) ||
        FAILED(hr = g_hudDev->CreateRasterizerState(&rd, &g_hudRaster)) ||
        FAILED(hr = g_hudDev->CreateDepthStencilState(&dd, &g_hudDepth))) {
        Log("InitHud: a D3D11 object failed 0x%08x: no fps counter", hr);
        ReleaseHud();
        return false;
    }
    g_hudReady = true;
    // (the counter's glyphs are made at the size they are drawn at: BuildHudFont, from DrawHud)
    Log("InitHud OK (fps HUD active, drawn with D3D11, feature level 0x%x)", level);
    return true;
}

// FPS counter font atlases: g_hudFontLA holds the 22 GeekSpeak_Outline4K glyphs (106 px tall, white with black outline)
// extracted at runtime from archives\4ktextures_essentialui.pak via hud_font_load.h. BuildHudFont area-downsamples
// them once per target scale (0.44 * backbufferHeight / 1440), tints them with a subtle drop shadow into two
// premultiplied RGBA8 atlases (cream for normal mode and the start-screen version line, red while uncapped physics is
// active), and uploads both. DrawHud draws pixel-aligned 1:1 quads using the font's advance, kerning, and kerning pairs.
static const float kHudFontScale = 0.44f;
struct HudGlyphPlace { int x, w, h; };
static HudGlyphPlace g_glyphPlace[HUD_GLYPH_COUNT];

// The outermost inked columns of character i's cell in g_hudFontLA (alpha above 8), at the font's size: the right
// corners measure the margin to the last character's ink, as the left one is to the first character's.
static void HudInkColumns(int i, int* left, int* right) {
    static int columns[HUD_GLYPH_COUNT][2];
    static bool made = false;
    if (!made) {
        for (int g = 0; g < HUD_GLYPH_COUNT; g++) {
            int l = HUD_GLYPHS[g].w, r = -1;
            for (int y = 0; y < HUD_FONT_H; y++)
                for (int x = 0; x < HUD_GLYPHS[g].w; x++)
                    if (g_hudFontLA[((size_t)y * HUD_FONT_W + HUD_GLYPHS[g].x + x) * 2 + 1] > 8) {
                        if (x < l) l = x;
                        if (x > r) r = x;
                    }
            columns[g][0] = r < 0 ? 0 : l;
            columns[g][1] = r < 0 ? HUD_GLYPHS[g].w : r + 1;
        }
        made = true;
    }
    *left = columns[i][0];
    *right = columns[i][1];
}

static void BuildHudFont(float scale) {
    SafeRelease(g_fontView);
    SafeRelease(g_fontViewRed);
    g_fontBuiltScale = scale;                                   // (a failure is not tried again every picture)
    static bool loaded = false;
    if (!loaded) {                                              // the characters themselves, once (hud_font_load.h)
        loaded = true;
        wchar_t pak[MAX_PATH] = L"";
        DWORD n = GetModuleFileNameW(nullptr, pak, MAX_PATH);
        wchar_t* slash = n && n < MAX_PATH ? wcsrchr(pak, L'\\') : nullptr;
        if (slash && wcslen(pak) + 36 < MAX_PATH) { slash[1] = 0; wcscat_s(pak, L"archives\\4ktextures_essentialui.pak"); }
        else pak[0] = 0;                                        // (a game folder path too long: no font, said in the log)
        char note[256];
        HudFontLoad(pak, note, sizeof(note));
        Log("fps counter font: %s", note);
    }
    if (!g_hudFontLA) return;
    int shadow = (int)(scale / kHudFontScale * 1.2f + 0.5f);
    if (shadow < 1) shadow = 1;
    int h = (int)ceilf(HUD_FONT_H * scale) + shadow, total = 0;
    for (int i = 0; i < HUD_GLYPH_COUNT; i++) {
        g_glyphPlace[i].x = total;
        g_glyphPlace[i].w = (int)ceilf(HUD_GLYPHS[i].w * scale) + shadow;
        g_glyphPlace[i].h = h;
        total += g_glyphPlace[i].w + 1;
    }
    const int whiteX = total;                                   // trailing 2 x 2 white block in the atlas
    total += 3;
    float* cover = (float*)malloc(sizeof(float) * total * h * 2);   // per pixel: alpha, alpha * luminance
    BYTE* pixels = (BYTE*)calloc((size_t)total * h, 4);
    if (!cover || !pixels) { free(cover); free(pixels); return; }
    const float cream[3] = { 110.0f, 218.0f, 252.0f };          // B, G, R
    const float red[3]   = { 50.0f,  50.0f,  235.0f };          // B, G, R (uncapped physics active)
    for (int i = 0; i < HUD_GLYPH_COUNT; i++) {
        const HudGlyphInfo& g = HUD_GLYPHS[i];
        const HudGlyphPlace& p = g_glyphPlace[i];
        for (int ty = 0; ty < h; ty++) {
            float y0 = ty / scale, y1 = (ty + 1) / scale;
            for (int tx = 0; tx < p.w; tx++) {
                float x0 = tx / scale, x1 = (tx + 1) / scale, a = 0.0f, fill = 0.0f;
                for (int sy = (int)floorf(y0); sy < (int)ceilf(y1) && sy < g.h; sy++) {
                    float wy = fminf(y1, sy + 1.0f) - fmaxf(y0, (float)sy);
                    for (int sx = (int)floorf(x0); sx < (int)ceilf(x1) && sx < g.w; sx++) {
                        float wx = fminf(x1, sx + 1.0f) - fmaxf(x0, (float)sx);
                        const unsigned char* la = g_hudFontLA + ((size_t)sy * HUD_FONT_W + g.x + sx) * 2;
                        a += wx * wy * la[1] / 255.0f;
                        fill += wx * wy * la[1] / 255.0f * la[0] / 255.0f;
                    }
                }
                float area = (x1 - x0) * (y1 - y0);
                float* c = cover + ((size_t)ty * total + p.x + tx) * 2;
                c[0] = a / area;
                c[1] = fill / area;
            }
        }
    }
    auto uploadAtlas = [&](const float tint[3], ID3D11ShaderResourceView** outView) -> HRESULT {
        memset(pixels, 0, (size_t)total * h * 4);
        for (int g = 0; g < HUD_GLYPH_COUNT; g++) {
            const HudGlyphPlace& p = g_glyphPlace[g];
            for (int ty = 0; ty < h; ty++) {
                for (int tx = 0; tx < p.w; tx++) {
                    const float* c = cover + ((size_t)ty * total + p.x + tx) * 2;
                    float under = 0.0f;
                    if (ty >= shadow && tx >= shadow)
                        under = cover[((size_t)(ty - shadow) * total + p.x + tx - shadow) * 2] * (60.0f / 255.0f);
                    BYTE* out = pixels + ((size_t)ty * total + p.x + tx) * 4;
                    for (int k = 0; k < 3; k++) out[k] = (BYTE)fminf(255.0f, c[1] * tint[k] + 0.5f);
                    out[3] = (BYTE)fminf(255.0f, (c[0] + under * (1.0f - c[0])) * 255.0f + 0.5f);
                }
            }
        }
        for (int ty = 0; ty < 2 && ty < h; ty++)
            for (int tx = 0; tx < 2; tx++) memset(pixels + ((size_t)ty * total + whiteX + tx) * 4, 255, 4);
        for (size_t idx = 0; idx < (size_t)total * h; idx++) {  // (B, G, R, A as made above -> the texture's R, G, B, A)
            BYTE t = pixels[idx * 4];
            pixels[idx * 4] = pixels[idx * 4 + 2];
            pixels[idx * 4 + 2] = t;
        }
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)total;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;                 // (premultiplied: blended ONE / INV_SRC_ALPHA)
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init = { pixels, (UINT)total * 4, 0 };
        ID3D11Texture2D* tex = nullptr;
        HRESULT hr = g_hudDev->CreateTexture2D(&td, &init, &tex);
        if (SUCCEEDED(hr)) hr = g_hudDev->CreateShaderResourceView(tex, nullptr, outView);
        SafeRelease(tex);
        if (FAILED(hr)) SafeRelease(*outView);
        return hr;
    };
    HRESULT hr = uploadAtlas(cream, &g_fontView);
    if (FAILED(hr)) { Log("BuildHudFont: the atlas texture failed 0x%08x", hr); }
    else {
        g_fontW = total;
        g_fontH = h;
        Log("fps counter font: scale %.3f, %d x %d", scale, total, h);
        HRESULT hrRed = uploadAtlas(red, &g_fontViewRed);
        if (FAILED(hrRed)) Log("BuildHudFont: the red atlas texture failed 0x%08x (counter stays cream)", hrRed);
    }
    free(cover);
    free(pixels);
}

// Where the game puts its picture in a back buffer of w x h: the whole of it when its shape is within 0.01 of 16:9,
// otherwise the largest 16:9 picture, centred. The same arithmetic as the game's own (exe+0xb91672..0xb916fc: float,
// the results cut to whole pixels), so the edges are the same to the pixel.
static void GamePicture(int w, int h, int* x, int* y, int* pictureW, int* pictureH) {
    const float wanted = 1.7777778f, shape = (float)w / (float)(h > 0 ? h : 1);
    *pictureW = w;
    *pictureH = h;
    if (fabs((double)shape - (double)wanted) > (double)0.01f) {
        if (wanted > shape) *pictureH = (int)((float)w / wanted);
        else *pictureW = (int)((float)h * wanted);
    }
    if (*pictureW < 1 || *pictureH < 1) { *pictureW = w; *pictureH = h; }
    *x = (w - *pictureW) / 2;
    *y = (h - *pictureH) / 2;
}
static void DrawHud(IDXGISwapChain* sc) {
    if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    g_frameCount++;
    if (!g_qpcLast.QuadPart) g_qpcLast = now;
    double elapsed = double(now.QuadPart - g_qpcLast.QuadPart) / double(g_qpcFreq.QuadPart);
    if (elapsed >= 0.25) {
        g_fps = g_frameCount / elapsed;
        g_frameCount = 0;
        g_qpcLast = now;
    }

    if (!g_hudReady && !g_hudInitTried) {
        if (!InitHud(sc)) return;
    }
    if (!g_hudReady) return;
    // The counter is always drawn (red while uncapped physics is active, cream otherwise); the version line is cream on the start screen.
    const bool showVersion = InterlockedCompareExchange(&g_frontEndNow, 0, 0) != 0;

    // the CURRENT back buffer's view (flip model rotates buffers)
    ID3D11Texture2D* back = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back) return;
    D3D11_TEXTURE2D_DESC bd = {};
    back->GetDesc(&bd);
    ID3D11RenderTargetView* target = GetTargetView(back);
    back->Release();
    if (!target) return;

    // Draw "FPS 123" using the game's font (no background box), pixel-aligned at 1:1 texels.
    // At 1440p, top-left places the left edge at x=14 and ink top at y=8 (glyph ink spans source rows 13..87).
    // Top right preserves the same edge-to-ink margin, anchored on the final glyph's ink. On the start screen the
    // version line goes in the bottom-left corner, whichever corner the counter is in.
    // In a window that is not 16:9 the game fits a 16:9 picture into the middle and leaves the rest black: the counter
    // belongs in the picture, so it is laid out on the picture's size and drawn through a viewport over the picture.
    int pictureX, pictureY, pictureW, pictureH;
    GamePicture((int)bd.Width, (int)bd.Height, &pictureX, &pictureY, &pictureW, &pictureH);
    const float W = (float)pictureW, H = (float)pictureH;
    float k = H / 1440.0f, scale = kHudFontScale * k;
    if (fabsf(scale - g_fontBuiltScale) > 0.0005f) BuildHudFont(scale);
    if (!g_fontView) return;
    char text[32];
    sprintf_s(text, "FPS %d", (int)(g_fps + 0.5));

    // the quads: two triangles each, x y in clip space, u v in the atlas
    float verts[kHudMaxQuads * 6 * 4];
    int quads = 0;
    auto quad = [&](float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
        if (quads >= kHudMaxQuads) return;
        const float l = x0 / W * 2.0f - 1.0f, r = x1 / W * 2.0f - 1.0f;
        const float t = 1.0f - y0 / H * 2.0f, b = 1.0f - y1 / H * 2.0f;
        u0 /= (float)g_fontW; u1 /= (float)g_fontW; v0 /= (float)g_fontH; v1 /= (float)g_fontH;
        const float q[24] = { l, t, u0, v0,  r, t, u1, v0,  l, b, u0, v1,  r, t, u1, v0,  r, b, u1, v1,  l, b, u0, v1 };
        memcpy(verts + quads * 24, q, sizeof(q));
        quads++;
    };
    // a line laid out from 0 (each character's cell left edge), then moved to the corner
    const LONG corner = InterlockedCompareExchange(&g_hudCorner, 0, 0);
    auto drawLine = [&](const char* line, float top, bool alwaysLeft) {
        struct Placed { float x; int i; } placed[48];
        int count = 0;
        float pen = 0.0f;
        char before = 0;
        for (const char* p = line; *p && count < 48; before = *p, ++p) {
            for (const HudKernPair* pair = HUD_KERN_PAIRS; pair->first; pair++)
                if (pair->first == before && pair->second == *p) pen += pair->amount * HUD_KERN_AMOUNT * scale;
            if (*p == ' ') { pen += (HUD_SPACE_STEP + HUD_SPACE_KERN) * scale; continue; }
            int i = 0;
            while (i < HUD_GLYPH_COUNT && HUD_GLYPHS[i].ch != *p) i++;
            if (i == HUD_GLYPH_COUNT) continue;
            const HudGlyphInfo& g = HUD_GLYPHS[i];
            placed[count].x = pen + g.kernLeft * scale;
            placed[count].i = i;
            count++;
            pen += (g.step + g.kernLeft + g.kernRight) * scale;
        }
        if (!count) return;
        float shift = 14.0f * k;                                         // top-left margin
        if ((corner & kHudRight) && !alwaysLeft) {
            int firstInk, lastInk, unused;
            HudInkColumns(placed[0].i, &firstInk, &unused);
            HudInkColumns(placed[count - 1].i, &unused, &lastInk);
            const float margin = 14.0f * k + placed[0].x + firstInk * scale;   // the left side's edge-to-ink
            shift = W - margin - (placed[count - 1].x + lastInk * scale);
        }
        for (int n = 0; n < count; n++) {
            const HudGlyphPlace& place = g_glyphPlace[placed[n].i];
            float x = floorf(shift + placed[n].x + 0.5f);
            quad(x, top, x + place.w, top + place.h,
                 (float)place.x, 0.0f, (float)(place.x + place.w), (float)place.h);
        }
    };
    const float top = floorf((8.0f / kHudFontScale - 13.0f) * scale + 0.5f);   // (the ink's top row 13 at 8 x k)
    drawLine(text, top, false);
    const int fpsQuads = quads;
    // the version: its ink's bottom (row 87, the digits' and the dot's foot) as far above the bottom edge as the
    // counter's ink is below the top
    if (showVersion) drawLine(kVersionLine, floorf(H - 8.0f * k - 88.0f * scale + 0.5f), true);
    if (!quads) return;

    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(g_hudCtx->Map(g_hudVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    memcpy(m.pData, verts, (size_t)quads * 24 * sizeof(float));
    g_hudCtx->Unmap(g_hudVB, 0);

    // the game's states saved, the counter's set, the draw, the game's put back as they were
    HudStateBackup saved;
    saved.Save(g_hudCtx);
    const UINT stride = 4 * sizeof(float), offset = 0;
    g_hudCtx->GSSetShader(nullptr, nullptr, 0);
    g_hudCtx->HSSetShader(nullptr, nullptr, 0);
    g_hudCtx->DSSetShader(nullptr, nullptr, 0);
    g_hudCtx->IASetInputLayout(g_hudLayout);
    g_hudCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_hudCtx->IASetVertexBuffers(0, 1, &g_hudVB, &stride, &offset);
    g_hudCtx->VSSetShader(g_hudVS, nullptr, 0);
    g_hudCtx->PSSetShader(g_hudPS, nullptr, 0);
    g_hudCtx->PSSetSamplers(0, 1, &g_hudSampler);
    const D3D11_VIEWPORT vp = { (float)pictureX, (float)pictureY, W, H, 0.0f, 1.0f };
    g_hudCtx->RSSetViewports(1, &vp);
    g_hudCtx->RSSetState(g_hudRaster);
    g_hudCtx->OMSetBlendState(g_hudBlend, nullptr, 0xffffffff);
    g_hudCtx->OMSetDepthStencilState(g_hudDepth, 0);
    g_hudCtx->OMSetRenderTargets(1, &target, nullptr);
    ID3D11ShaderResourceView* counterView = (UncappedPhysicsActive() && g_fontViewRed) ? g_fontViewRed : g_fontView;
    if (counterView == g_fontView || quads == fpsQuads) {
        g_hudCtx->PSSetShaderResources(0, 1, &counterView);
        g_hudCtx->Draw((UINT)quads * 6, 0);
    } else {
        if (fpsQuads > 0) {
            g_hudCtx->PSSetShaderResources(0, 1, &counterView);
            g_hudCtx->Draw((UINT)fpsQuads * 6, 0);
        }
        g_hudCtx->PSSetShaderResources(0, 1, &g_fontView);
        g_hudCtx->Draw((UINT)(quads - fpsQuads) * 6, (UINT)fpsQuads * 6);
    }
    saved.Restore(g_hudCtx);
}

static void LogPresentStats(bool force) {
    if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!g_statLast.QuadPart) { g_statLast = now; return; }
    double elapsed = double(now.QuadPart - g_statLast.QuadPart) / double(g_qpcFreq.QuadPart);
    if (!force && elapsed < 2.0) return;
    double fps = elapsed > 0 ? g_statFrames / elapsed : 0.0;
    Log("STAT presents=%d fps=%.1f gap_avg=%.2fms gap_min=%.2f gap_max=%.2f getbuffer_game=%d interval=%u flags=0x%x",
        g_statFrames, fps,
        g_statFrames ? g_statGapSum / g_statFrames : 0.0,
        g_statGapMin > 1e8 ? 0.0 : g_statGapMin,
        g_statGapMax,
        g_getBufferGame, g_lastInterval, g_lastFlags);
    g_statFrames = 0; g_statGapSum = 0; g_statGapMin = 1e9; g_statGapMax = 0;
    g_statLast = now;
}

#include "hud_sheets.h"
#include "caustic_sheet.h"  // interpolated underwater caustic sheet
#include "sheet_launch.h"

// The present's work, then `real` (the next in the chain): DetourPresent's (MinHook's trampoline) or the entry of DXGI's
// table (TablePresent).
static HRESULT PresentBody(IDXGISwapChain* sc, UINT interval, UINT flags, PFN_Present real) {
    if (!IsGameSwapChain(sc) || t_inPresent) return real(sc, interval, flags);
    UINT raw = interval;
    LateInstall("a present");
    HudSheets::OnPresent(sc);
    CausticSheet::OnPresent(sc);
    PresentPacing(interval, raw);
    if (InterlockedCompareExchange(&g_menuPatchStarted, 1, 0) == 0) {
        InstallMenuValueHook();
    }
    g_lastInterval = interval;
    g_lastFlags = flags;
    t_inPresent++;
    if (!t_counterDrawn) DrawHud(sc);
    if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (g_prevPresent.QuadPart) {
        double gap = double(now.QuadPart - g_prevPresent.QuadPart) * 1000.0 / double(g_qpcFreq.QuadPart);
        g_statFrames++; g_statGapSum += gap;
        if (gap < g_statGapMin) g_statGapMin = gap;
        if (gap > g_statGapMax) g_statGapMax = gap;
    }
    g_prevPresent = now;
    g_presentTick++;
    if ((g_presentTick & 127) == 0) LogPresentStats(false);
    const UINT presentFlags = FlipPresentFlags(interval, flags);
    HRESULT hr = real(sc, interval, presentFlags);
    if (hr == DXGI_ERROR_INVALID_CALL && presentFlags != flags) {   // (exclusive fullscreen the fix did not see)
        InterlockedExchange(&g_flipExclusive, 1);
        hr = real(sc, interval, flags);
    }
    InterlockedExchange(&g_presentOccluded, hr == DXGI_STATUS_OCCLUDED ? 1 : 0);
    t_inPresent--;
    return hr;
}

static HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* sc, UINT interval, UINT flags) {
    return PresentBody(sc, interval, flags, g_realPresent);
}

static HRESULT Present1Body(IDXGISwapChain1* sc1, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params,
                            PFN_Present1 real) {
    if (!IsGameSwapChain(sc1) || t_inPresent) return real(sc1, interval, flags, params);
    UINT raw = interval;
    PresentPacing(interval, raw);
    t_inPresent++;
    if (!t_counterDrawn) DrawHud(sc1);
    const UINT presentFlags = FlipPresentFlags(interval, flags);
    HRESULT hr = real(sc1, interval, presentFlags, params);
    if (hr == DXGI_ERROR_INVALID_CALL && presentFlags != flags) {   // (exclusive fullscreen the fix did not see)
        InterlockedExchange(&g_flipExclusive, 1);
        hr = real(sc1, interval, flags, params);
    }
    InterlockedExchange(&g_presentOccluded, hr == DXGI_STATUS_OCCLUDED ? 1 : 0);
    t_inPresent--;
    return hr;
}

static HRESULT STDMETHODCALLTYPE DetourPresent1(IDXGISwapChain1* sc1, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    return Present1Body(sc1, interval, flags, params, g_realPresent1);
}

// Release cached back-buffer RTVs before ResizeBuffers.
static void LogResize(const char* what, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, HRESULT hr) {
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 32)
        Log("%s: buffers %u, %ux%u format %u flags 0x%x -> hr 0x%08lx", what, n,
            w, h, (unsigned)f, fl, (unsigned long)hr);
}
// real: DXGI's ResizeBuffers as the caller reaches it (the detour's trampoline or, on the Xbox build, the game's swap
// chain's own table entry). It fails while anything still holds a back buffer, and the game then crashes at its next
// present (its view of the back buffer is gone): so the counter's views must be let go in every call.
static HRESULT ResizeBody(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, PFN_ResizeBuffers real) {
    if (!IsGameSwapChain(sc) || t_inResize) return real(sc, n, w, h, f, fl);
    ReleaseHud();
    g_hudInitTried = false;
    if (g_flipBuffers) {                                // (the flip model's buffer count and tearing flag stay)
        n = g_flipBuffers;
        fl = (fl & ~(UINT)DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | (g_flipFlags & (UINT)DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    }
    t_inResize++;
    HRESULT hr = real(sc, n, w, h, f, fl);
    t_inResize--;
    g_refreshHz = 0;                                    // (a mode or monitor change: read again)
    LogResize("ResizeBuffers", n, w, h, f, fl, hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE DetourResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    return ResizeBody(sc, n, w, h, f, fl, g_realResizeBuffers);
}
static HRESULT Resize1Body(IDXGISwapChain3* sc3, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT* mask,
                           IUnknown* const* queues, PFN_ResizeBuffers1 real) {
    if (!IsGameSwapChain(sc3) || t_inResize) return real(sc3, n, w, h, f, fl, mask, queues);
    ReleaseHud();
    g_hudInitTried = false;
    if (g_flipBuffers) {                                // (the flip model's buffer count and tearing flag stay)
        n = g_flipBuffers;
        fl = (fl & ~(UINT)DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | (g_flipFlags & (UINT)DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    }
    t_inResize++;
    HRESULT hr = real(sc3, n, w, h, f, fl, mask, queues);
    t_inResize--;
    g_refreshHz = 0;                                    // (a mode or monitor change: read again)
    LogResize("ResizeBuffers1", n, w, h, f, fl, hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE DetourResizeBuffers1(IDXGISwapChain3* sc3, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl,
                                                      const UINT* mask, IUnknown* const* queues) {
    return Resize1Body(sc3, n, w, h, f, fl, mask, queues, g_realResizeBuffers1);
}

// ---------------- the game's swap chain's own table ----------------
// The game's swap chain gets a function table of its own: a copy of DXGI's with a few entries replaced by the fix's, which
// then call the entries of DXGI's table (with whatever hooks DXGI's code or table has). Only this object's table pointer
// changes; DXGI's code and table are only read. So these come before every overlay and recorder, however late they hook
// DXGI. The MinHook detours stay (t_inPresent and t_inResize keep the work to once per call).
// Steam: only the counter is drawn here (Present, Present1). OBS's Game Capture puts its hook in front of the fix's detour
// and copied the picture before the counter was drawn: it was missing in the video unless "Capture third-party overlays"
// was on. Everything else of a present stays in the detour, where RTSS's limiter and the frame pacing have their order.
// Xbox: the whole present and the resizes. There RivaTuner (RTSSHooks64.dll) hooks DXGI's Present after the fix, replaces
// the fix's detour jump with its own, and its call of the "original" runs DXGI's unhooked code: after the first frame the
// game's presents no longer reached the fix (no counter, no cap), and RTSS re-hooks if the fix puts its detour back in
// front. It does the same to ResizeBuffers, during the first one: the second change of the window's size or the resolution
// went past the fix, failed on the counter's views and crashed the game (exe+0xb76b58, the game's present without its view).
static void** g_dxgiTable = nullptr;                            // (its entries are read at each call: an overlay may change them)
static void CounterFirst(IDXGISwapChain* sc) {
    if (!IsGameSwapChain(sc) || t_inPresent) return;
    t_inPresent++;                                              // (as in the detour: DXGI's inner calls go straight through)
    DrawHud(sc);
    t_inPresent--;
    t_counterDrawn = true;
}
static HRESULT STDMETHODCALLTYPE TablePresent(IDXGISwapChain* sc, UINT interval, UINT flags) {
    const PFN_Present next = (PFN_Present)g_dxgiTable[8];
    if (Exe::xbox) return PresentBody(sc, interval, flags, next);
    CounterFirst(sc);
    const HRESULT hr = next(sc, interval, flags);
    t_counterDrawn = false;
    return hr;
}
static HRESULT STDMETHODCALLTYPE TablePresent1(IDXGISwapChain1* sc1, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    const PFN_Present1 next = (PFN_Present1)g_dxgiTable[22];
    if (Exe::xbox) return Present1Body(sc1, interval, flags, params, next);
    CounterFirst(sc1);
    const HRESULT hr = next(sc1, interval, flags, params);
    t_counterDrawn = false;
    return hr;
}
static HRESULT STDMETHODCALLTYPE TableResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    return ResizeBody(sc, n, w, h, f, fl, (PFN_ResizeBuffers)g_dxgiTable[13]);
}
static HRESULT STDMETHODCALLTYPE TableResizeBuffers1(IDXGISwapChain3* sc3, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl,
                                                     const UINT* mask, IUnknown* const* queues) {
    return Resize1Body(sc3, n, w, h, f, fl, mask, queues, (PFN_ResizeBuffers1)g_dxgiTable[39]);
}
static bool Has(IUnknown* o, REFIID id) {
    IUnknown* p = nullptr;
    if (FAILED(o->QueryInterface(id, (void**)&p)) || !p) return false;
    p->Release();
    return true;
}
static void OwnTable(IDXGISwapChain* sc) {
    static void* own[41];
    // (as many entries as the object's newest interface has)
    const int count = Has(sc, __uuidof(IDXGISwapChain4)) ? 41 : Has(sc, __uuidof(IDXGISwapChain3)) ? 40 :
                      Has(sc, __uuidof(IDXGISwapChain2)) ? 36 : Has(sc, __uuidof(IDXGISwapChain1)) ? 29 : 18;
    g_dxgiTable = *(void***)sc;
    memcpy(own, g_dxgiTable, count * sizeof(void*));
    own[8] = (void*)&TablePresent;
    if (count > 22) own[22] = (void*)&TablePresent1;
    if (Exe::xbox) own[13] = (void*)&TableResizeBuffers;
    if (Exe::xbox && count > 39) own[39] = (void*)&TableResizeBuffers1;
    *(void***)sc = own;
    Log("swap chain: its own table of %d entries (%s first, then DXGI and every overlay)", count,
        Exe::xbox ? "Present and the resizes: the fix" : "the counter");
}

static volatile LONG g_swapChainHooked = 0;     // only one swap chain for this game: the first made

#include "unwritten_buffer_fix.h"  // no white picture with Bloom off: buffers nothing draws into start black

// From the factory's CreateSwapChain* detours: the game's swap chain (the first made) becomes g_gameSc and DXGI's
// swap chain functions get their detours (found in its table, which is only read); any later one is left alone.
static void HookSwapchain(IUnknown* made) {
    IDXGISwapChain* sc = nullptr;
    if (FAILED(made->QueryInterface(__uuidof(IDXGISwapChain), (void**)&sc)) || !sc) return;
    DXGI_SWAP_CHAIN_DESC sd = {};
    sc->GetDesc(&sd);
    if (InterlockedCompareExchange(&g_swapChainHooked, 1, 0) != 0) {
        static volatile LONG logged = 0;
        if (sc != g_gameSc && InterlockedIncrement(&logged) <= 8)
            Log("swap chain: another made (%ux%u, window %p): not the game's, left alone", sd.BufferDesc.Width,
                sd.BufferDesc.Height, sd.OutputWindow);
        sc->Release();
        return;
    }
    UnwrittenBufferFix::OnDevice(sc);
    g_gameSc = sc;                               // (before the detours go on: the game's first present is seen)
    void** table = *(void***)sc;
    bool present = DetourOn(table[8], (void*)&DetourPresent, (void**)&g_realPresent, "IDXGISwapChain::Present");
    DetourOn(table[9], (void*)&DetourGetBuffer, (void**)&g_realGetBuffer, "IDXGISwapChain::GetBuffer");
    DetourOn(table[10], (void*)&DetourSetFullscreenState, (void**)&g_realSetFullscreenState, "IDXGISwapChain::SetFullscreenState");
    DetourOn(table[13], (void*)&DetourResizeBuffers, (void**)&g_realResizeBuffers, "IDXGISwapChain::ResizeBuffers");
    DetourOn(table[14], (void*)&DetourResizeTarget, (void**)&g_realResizeTarget, "IDXGISwapChain::ResizeTarget");
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1)) && sc1) {
        DetourOn((*(void***)sc1)[22], (void*)&DetourPresent1, (void**)&g_realPresent1, "IDXGISwapChain1::Present1");
        sc1->Release();
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) {
        DetourOn((*(void***)sc3)[39], (void*)&DetourResizeBuffers1, (void**)&g_realResizeBuffers1, "IDXGISwapChain3::ResizeBuffers1");
        sc3->Release();
    }
    if (present) Log("Swapchain hooked (detours on DXGI's own code)");
    else Log("Swapchain NOT hooked: no detour on Present, the fix's present work is off");
    OwnTable(sc);                                // (last: the detours above were found in DXGI's own table)
    BOOL fullscreen = FALSE;
    Log("swap chain: %ux%u format %u, %u buffers, effect %u, windowed %d, usage 0x%x, flags 0x%x, refresh %u/%u, "
        "window %p", sd.BufferDesc.Width, sd.BufferDesc.Height, sd.BufferDesc.Format, sd.BufferCount, sd.SwapEffect,
        sd.Windowed, sd.BufferUsage, sd.Flags, sd.BufferDesc.RefreshRate.Numerator,
        sd.BufferDesc.RefreshRate.Denominator, sd.OutputWindow);
    if (SUCCEEDED(sc->GetFullscreenState(&fullscreen, nullptr)))
        Log("swap chain: fullscreen state %d", fullscreen);
    sc->Release();
}

// ---------------- factory CreateSwapChain* detours ----------------
// Read from IDXGIFactory2's vtable (without modifying the vtable): slots 10 CreateSwapChain,
// 15 CreateSwapChainForHwnd, 16 CreateSwapChainForCoreWindow, 24 CreateSwapChainForComposition.
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChain)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChainForHwnd)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChainForCoreWindow)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChainForComposition)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
static PFN_CreateSwapChain g_realCreateSwapChain = nullptr;
static PFN_CreateSwapChainForHwnd g_realCreateSwapChainForHwnd = nullptr;
static PFN_CreateSwapChainForCoreWindow g_realCreateSwapChainForCoreWindow = nullptr;
static PFN_CreateSwapChainForComposition g_realCreateSwapChainForComposition = nullptr;
static thread_local int t_inCreate = 0;                 // (DXGI's inner calls: straight through)


static HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    if (t_inCreate) return g_realCreateSwapChain(self, dev, desc, out);
    DXGI_SWAP_CHAIN_DESC d = {};
    DXGI_SWAP_CHAIN_DESC* pd = desc;
    if (desc) {
        d = *desc;
        if (d.OutputWindow) { g_gameWindow = d.OutputWindow; g_refreshHz = 0; }
        // (fullscreen at its own size, or the monitor's if none given: that mode's highest rate; windowed: the rate the
        // monitor runs at now)
        int hz = !d.Windowed ? GetMaxRefreshForMode(d.BufferDesc.Width, d.BufferDesc.Height) : GetRefreshHz();
        if (hz > 0 && d.BufferDesc.RefreshRate.Numerator != (UINT)hz) {
            static bool loggedRr = false;
            if (!loggedRr) {
                Log("RefreshRate fixup: desc %u/%u -> %d/1 (fullscreen uses real refresh)",
                    d.BufferDesc.RefreshRate.Numerator, d.BufferDesc.RefreshRate.Denominator, hz);
                loggedRr = true;
            }
            d.BufferDesc.RefreshRate.Numerator = (UINT)hz;
            d.BufferDesc.RefreshRate.Denominator = 1;
        }
        pd = &d;
    }
    // (the game's swap chain, the first made: in the flip model, see g_flipBuffers)
    const bool flip = desc && !g_swapChainHooked && FlipFormatOk(d.BufferDesc.Format, d.SampleDesc.Count);
    DXGI_SWAP_CHAIN_DESC game = d;
    if (flip) {
        g_flipTearing = TearingSupported(self);
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.BufferCount = kFlipBuffers;
        if (g_flipTearing) d.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    t_inCreate++;
    HRESULT hr = g_realCreateSwapChain(self, dev, pd, out);
    if (flip) {
        if (SUCCEEDED(hr)) {
            g_flipBuffers = kFlipBuffers;
            g_flipFlags = d.Flags;
            InterlockedExchange(&g_flipExclusive, d.Windowed ? 0 : 1);
            Log("swap chain: made in the flip model (game's: effect %u, %u buffers), %u buffers, tearing %d",
                game.SwapEffect, game.BufferCount, d.BufferCount, g_flipTearing ? 1 : 0);
        } else {
            Log("swap chain: the flip model refused (hr 0x%08lx): the game's own", (unsigned long)hr);
            d = game;
            hr = g_realCreateSwapChain(self, dev, pd, out);
        }
    }
    t_inCreate--;
    if (SUCCEEDED(hr) && out && *out) HookSwapchain(*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out) {
    if (t_inCreate) return g_realCreateSwapChainForHwnd(self, dev, hwnd, desc, fd, o, out);
    if (hwnd) { g_gameWindow = hwnd; g_refreshHz = 0; }
    DXGI_SWAP_CHAIN_DESC1 d = {};
    const DXGI_SWAP_CHAIN_DESC1* pd = desc;
    if (desc) {
        d = *desc;
        pd = &d;
    }
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fdLocal = {};
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pfd = fd;
    if (fd && !fd->Windowed) {
        int hz = desc ? GetMaxRefreshForMode(desc->Width, desc->Height) : GetMaxRefreshForMode(0, 0);
        if (hz > 0) {
            fdLocal = *fd;
            fdLocal.RefreshRate.Numerator = (UINT)hz;
            fdLocal.RefreshRate.Denominator = 1;
            pfd = &fdLocal;
        }
    }
    const bool flip = desc && !g_swapChainHooked && FlipFormatOk(d.Format, d.SampleDesc.Count) &&
                      d.Scaling != DXGI_SCALING_NONE;
    DXGI_SWAP_CHAIN_DESC1 game = d;
    if (flip) {
        g_flipTearing = TearingSupported(self);
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.BufferCount = kFlipBuffers;
        if (g_flipTearing) d.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    t_inCreate++;
    HRESULT hr = g_realCreateSwapChainForHwnd(self, dev, hwnd, pd, pfd, o, out);
    if (flip) {
        if (SUCCEEDED(hr)) {
            g_flipBuffers = kFlipBuffers;
            g_flipFlags = d.Flags;
            InterlockedExchange(&g_flipExclusive, (pfd && !pfd->Windowed) ? 1 : 0);
            Log("swap chain: made in the flip model (game's: effect %u, %u buffers), %u buffers, tearing %d",
                game.SwapEffect, game.BufferCount, d.BufferCount, g_flipTearing ? 1 : 0);
        } else {
            Log("swap chain: the flip model refused (hr 0x%08lx): the game's own", (unsigned long)hr);
            d = game;
            hr = g_realCreateSwapChainForHwnd(self, dev, hwnd, pd, pfd, o, out);
        }
    }
    t_inCreate--;
    if (SUCCEEDED(hr) && out && *out) HookSwapchain(*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE HookCreateSwapChainForCoreWindow(IDXGIFactory2* self, IUnknown* dev, IUnknown* window, const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* o, IDXGISwapChain1** out) {
    if (t_inCreate) return g_realCreateSwapChainForCoreWindow(self, dev, window, desc, o, out);
    t_inCreate++;
    HRESULT hr = g_realCreateSwapChainForCoreWindow(self, dev, window, desc, o, out);
    t_inCreate--;
    if (SUCCEEDED(hr) && out && *out) HookSwapchain(*out);
    return hr;
}
static HRESULT STDMETHODCALLTYPE HookCreateSwapChainForComposition(IDXGIFactory2* self, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* o, IDXGISwapChain1** out) {
    if (t_inCreate) return g_realCreateSwapChainForComposition(self, dev, desc, o, out);
    t_inCreate++;
    HRESULT hr = g_realCreateSwapChainForComposition(self, dev, desc, o, out);
    t_inCreate--;
    if (SUCCEEDED(hr) && out && *out) HookSwapchain(*out);
    return hr;
}

// From CreateDXGIFactory*: the factory's CreateSwapChain* get their detours, once (DetourOn keeps what it made).
static void PatchFactory(IUnknown* facUnk) {
    if (g_realCreateSwapChain) return;                   // (done: the detours are on DXGI's code, for every factory)
    IDXGIFactory* fac = nullptr;
    if (FAILED(facUnk->QueryInterface(__uuidof(IDXGIFactory), (void**)&fac)) || !fac) return;
    bool made = DetourOn((*(void***)fac)[10], (void*)&HookCreateSwapChain, (void**)&g_realCreateSwapChain,
                         "IDXGIFactory::CreateSwapChain");
    IDXGIFactory2* fac2 = nullptr;
    if (SUCCEEDED(fac->QueryInterface(__uuidof(IDXGIFactory2), (void**)&fac2)) && fac2) {
        void** table = *(void***)fac2;
        DetourOn(table[15], (void*)&HookCreateSwapChainForHwnd, (void**)&g_realCreateSwapChainForHwnd,
                 "IDXGIFactory2::CreateSwapChainForHwnd");
        DetourOn(table[16], (void*)&HookCreateSwapChainForCoreWindow, (void**)&g_realCreateSwapChainForCoreWindow,
                 "IDXGIFactory2::CreateSwapChainForCoreWindow");
        DetourOn(table[24], (void*)&HookCreateSwapChainForComposition, (void**)&g_realCreateSwapChainForComposition,
                 "IDXGIFactory2::CreateSwapChainForComposition");
        fac2->Release();
    }
    if (made) Log("Factory hooked (detours on DXGI's own code; the factory and its table untouched)");
    fac->Release();
}

// ---------------- exported functions ----------------
extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** ppFactory) {
    if (!pCreateDXGIFactory) return E_FAIL;
    if (!Exe::steam && !Exe::xbox) return pCreateDXGIFactory(riid, ppFactory);   // (not a supported build: the fix stays off)
    LateInstall("CreateDXGIFactory");
    HRESULT hr = pCreateDXGIFactory(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactory((IUnknown*)*ppFactory);
    return hr;
}
extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    if (!pCreateDXGIFactory1) return E_FAIL;
    if (!Exe::steam && !Exe::xbox) return pCreateDXGIFactory1(riid, ppFactory);
    LateInstall("CreateDXGIFactory1");
    HRESULT hr = pCreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactory((IUnknown*)*ppFactory);
    return hr;
}
extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory) {
    if (!pCreateDXGIFactory2) return E_FAIL;
    if (!Exe::steam && !Exe::xbox) return pCreateDXGIFactory2(flags, riid, ppFactory);
    LateInstall("CreateDXGIFactory2");
    HRESULT hr = pCreateDXGIFactory2(flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactory((IUnknown*)*ppFactory);
    return hr;
}

// simple pass-throughs
#define FWD0(ret, name, defret) \
    extern "C" ret WINAPI name() { \
        typedef ret (WINAPI* fn_t)(); \
        static fn_t f = nullptr; \
        if (!f) f = (fn_t)GetProcAddress(g_real, #name); \
        if (!f) return defret; \
        return f(); \
    }

FWD0(HRESULT, DXGIDeclareAdapterRemovalSupport, E_NOTIMPL)
FWD0(HRESULT, DXGIDisableVBlankVirtualization, E_NOTIMPL)

extern "C" HRESULT WINAPI DXGIGetDebugInterface1(UINT flags, REFIID riid, void** pDebug) {
    typedef HRESULT(WINAPI* fn_t)(UINT, REFIID, void**);
    static fn_t f = nullptr;
    if (!f) f = (fn_t)GetProcAddress(g_real, "DXGIGetDebugInterface1");
    if (!f) return E_NOTIMPL;
    return f(flags, riid, pDebug);
}

extern "C" HRESULT WINAPI ApplyCompatResolutionQuirking(UINT a, void* b) {
    typedef HRESULT(WINAPI* fn_t)(UINT, void*);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "ApplyCompatResolutionQuirking"); if (!f) return S_OK; }
    return f(a, b);
}
extern "C" HRESULT WINAPI CompatString(const char* a, ULONG* b, char* c, BOOL d) {   // (all four arguments passed on)
    typedef HRESULT(WINAPI* fn_t)(const char*, ULONG*, char*, BOOL);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "CompatString"); if (!f) return E_NOTIMPL; }
    return f(a, b, c, d);
}
extern "C" HRESULT WINAPI CompatValue(const char* a, void* b) {
    typedef HRESULT(WINAPI* fn_t)(const char*, void*);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "CompatValue"); if (!f) return E_NOTIMPL; }
    return f(a, b);
}
extern "C" HRESULT WINAPI DXGID3D10CreateDevice(void* a, const GUID* b, void* c, UINT d, void* e, void** f2) {
    typedef HRESULT(WINAPI* fn_t)(void*, const GUID*, void*, UINT, void*, void**);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "DXGID3D10CreateDevice"); if (!f) return E_NOTIMPL; }
    return f(a, b, c, d, e, f2);
}
extern "C" HRESULT WINAPI DXGID3D10CreateLayeredDevice(const void* a, SIZE_T b, void* c, const GUID* d, void** e) {
    typedef HRESULT(WINAPI* fn_t)(const void*, SIZE_T, void*, const GUID*, void**);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "DXGID3D10CreateLayeredDevice"); if (!f) return E_NOTIMPL; }
    return f(a, b, c, d, e);
}
extern "C" SIZE_T WINAPI DXGID3D10GetLayeredDeviceSize(const void* a, SIZE_T b) {
    typedef SIZE_T(WINAPI* fn_t)(const void*, SIZE_T);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "DXGID3D10GetLayeredDeviceSize"); if (!f) return 0; }
    return f(a, b);
}
extern "C" HRESULT WINAPI DXGID3D10RegisterLayers(const void* a, UINT b) {
    typedef HRESULT(WINAPI* fn_t)(const void*, UINT);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "DXGID3D10RegisterLayers"); if (!f) return E_NOTIMPL; }
    return f(a, b);
}
extern "C" void WINAPI DXGIDumpJournal(void* a) {
    typedef void(WINAPI* fn_t)(void*);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "DXGIDumpJournal"); if (!f) return; }
    f(a);
}
extern "C" void WINAPI DXGIReportAdapterConfiguration(void* a) {   // (its one argument passed on)
    typedef void(WINAPI* fn_t)(void*);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "DXGIReportAdapterConfiguration"); if (!f) return; }
    f(a);
}
extern "C" HRESULT WINAPI PIXBeginCapture(UINT a, const void* b) {
    typedef HRESULT(WINAPI* fn_t)(UINT, const void*);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "PIXBeginCapture"); if (!f) return E_NOTIMPL; }
    return f(a, b);
}
extern "C" HRESULT WINAPI PIXEndCapture(UINT a) {
    typedef HRESULT(WINAPI* fn_t)(UINT);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "PIXEndCapture"); if (!f) return E_NOTIMPL; }
    return f(a);
}
extern "C" HRESULT WINAPI PIXGetCaptureState(void) {
    typedef HRESULT(WINAPI* fn_t)(void);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "PIXGetCaptureState"); if (!f) return E_NOTIMPL; }
    return f();
}
extern "C" HRESULT WINAPI SetAppCompatStringPointer(UINT a, const char* b) {
    typedef HRESULT(WINAPI* fn_t)(UINT, const char*);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "SetAppCompatStringPointer"); if (!f) return E_NOTIMPL; }
    return f(a, b);
}
extern "C" HRESULT WINAPI UpdateHMDEmulationStatus(int a) {
    typedef HRESULT(WINAPI* fn_t)(int);
    static fn_t f = nullptr;
    if (!f) { f = (fn_t)GetProcAddress(g_real, "UpdateHMDEmulationStatus"); if (!f) return E_NOTIMPL; }
    return f(a);
}

// ---------------- init ----------------
static void LoadReal() {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscat_s(sys, L"\\dxgi.dll");
    g_real = LoadLibraryW(sys);
}

// ---------------- high-resolution timer ----------------
typedef UINT(WINAPI* PFN_timeBeginPeriod)(UINT);
typedef LONG(WINAPI* PFN_NtSetTimerResolution)(ULONG, BOOLEAN, PULONG);
typedef LONG(WINAPI* PFN_NtQueryTimerResolution)(PULONG, PULONG, PULONG);

static void RaiseTimerResolution() {
    HMODULE wm = LoadLibraryW(L"winmm.dll");
    if (wm) {
        PFN_timeBeginPeriod p = (PFN_timeBeginPeriod)GetProcAddress(wm, "timeBeginPeriod");
        if (p) {
            UINT r = p(1);
            Log("timeBeginPeriod(1) -> %u", r);
        }
    }
    ULONG desired = 5000;
    HMODULE ntd = GetModuleHandleW(L"ntdll.dll");
    if (ntd) {
        PFN_NtQueryTimerResolution q = (PFN_NtQueryTimerResolution)GetProcAddress(ntd, "NtQueryTimerResolution");
        PFN_NtSetTimerResolution s = (PFN_NtSetTimerResolution)GetProcAddress(ntd, "NtSetTimerResolution");
        ULONG mn = 0, mx = 0, cur = 0;
        if (q) q(&mn, &mx, &cur);
        Log("timer resolution before: cur=%u (0.1us units) min=%u max=%u", cur, mn, mx);
        if (s) {
            ULONG newcur = 0;
            LONG st = s(desired, TRUE, &newcur);
            ULONG after = 0;
            if (q) q(&mn, &mx, &after);
            Log("NtSetTimerResolution(%u=%.4fms) status=0x%x new=%u -> effective cur=%u", desired, desired / 10000.0, (unsigned)st, newcur, after);
        }
    }
}

// ---------------- Sleep IAT hook: neutralize the engine frame-pump sleep ----------------
// The engine's frame pacer (exe+0x27C80) calls Sleep(1) once per frame from
// exe+0x27C95; that wait quantizes to the SYSTEM timer tick, which caps framerate
// near ~400 fps and makes the fps follow other apps' timer requests. Convert only
// that call site to Sleep(0) so the pump yields and the fix's QPC limiter owns pacing.
typedef VOID(WINAPI* PFN_Sleep)(DWORD);
static PFN_Sleep g_realSleep = nullptr;
static LONG64 g_pacerRva = 0;                  // the pacer's Sleep call in the running build

extern "C" VOID WINAPI HookSleep(DWORD ms) {
    void* ra = _ReturnAddress();
    LONG64 rva = (LONG64)((BYTE*)ra - (BYTE*)GetModuleHandleW(nullptr));
    if (g_pacerRva && rva == g_pacerRva && ms > 0) {
        static volatile LONG logged = 0;
        if (InterlockedCompareExchange(&logged, 1, 0) == 0)
            Log("pacer sleep intercepted (caller %llx) -> Sleep(0) from now on", (unsigned long long)g_pacerRva);
        ms = 0;   // yield only; do not wait a timer tick
    }
    g_realSleep(ms);
}

static void InstallSleepHook() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) { Log("Sleep hook: kernel32 not loaded"); return; }
    g_realSleep = (PFN_Sleep)GetProcAddress(k32, "Sleep");
    if (!g_realSleep) { Log("Sleep hook: no proc"); return; }
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    g_pacerRva = Exe::Rva(0x27c9b);
    void** slot = (void**)Exe::At(base, 0x1381570);
    if (!slot) { Log("Sleep hook: no import slot known for this build"); return; }
    if (*slot != (void*)g_realSleep) {
        // (the Xbox build imports Sleep through api-ms-win-core-synch: KernelBase's own, not kernel32's thunk)
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        PFN_Sleep kbSleep = kb ? (PFN_Sleep)GetProcAddress(kb, "Sleep") : nullptr;
        if (!kbSleep || *slot != (void*)kbSleep) { Log("Sleep hook: IAT slot mismatch (%p)", *slot); return; }
        g_realSleep = kbSleep;
    }
    DWORD old = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        *slot = (void*)&HookSleep;
        VirtualProtect(slot, sizeof(void*), old, &old);
        Log("Sleep hook installed (engine pacer un-throttled)");
    }
}

// ---------------- options spinner fix: kill the type-8 spurious step ----------------
// In the element event callback's switch (exe+0x813BDE = the case body for event
// type 8), fast mouse clicking generated spurious +1 steps on every options spinner,
// making values bounce/skip (the "sorting bug"). Keyboard/right-arrow navigation uses
// event type 7, which takes a different case (0x813BC6) and must keep working.
// The type-8 case body is exactly 7 bytes; replace it with a jump to the common
// "no navigation" exit (0x813c09). The following `je 0x813c09` at 0x813BE5 is shared
// with the type-7 path and is NOT touched.
//   0x813BDE: 80 BF BD 00 00 00 00  cmp byte [rdi+0xBD],0
//   0x813BE5: 0F 84 ...            je 0x813c09
// patch:    E9 26 00 00 00 90 90   jmp 0x813c09 + nops
// Xbox build: the same callback is exe+0x7ed900, its switch a jump table (0x7edacc): type 8 -> 0x7ed9c5,
// type 7 (keyboard) -> 0x7ed996.
//   0x7ed9c5: 38 93 BD 00 00 00  cmp [rbx+0xBD],dl (dl = 0)  |  0x7ed9cb: 74 22  je 0x7ed9ef (the no-navigation exit)
//   0x7ed9cd: mov rax,[rbx] .. 0x7ed9d0: call [rax+0xF0] (step right; the type-7 path enters at 0x7ed9d0, untouched)
// patch:     EB 28 90 90 90 90  jmp 0x7ed9ef + nops
static void ApplySpinnerFixXbox(BYTE* base) {
    BYTE* site = Exe::At(base, 0x813bde);
    static const BYTE expect[8] = { 0x38, 0x93, 0xBD, 0x00, 0x00, 0x00, 0x74, 0x22 };
    if (!site || site != base + 0x7ed9c5 || memcmp(site, expect, sizeof(expect)) != 0 ||
        *(INT32*)(base + 0x7edacc + 8 * 4) != 0x7ed9c5 || *(INT32*)(base + 0x7edacc + 7 * 4) != 0x7ed996) {
        Log("spinner fix (Xbox build): the callback's code is not as read, skipped");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old)) { Log("spinner fix (Xbox build): VirtualProtect failed"); return; }
    static const BYTE patch[6] = { 0xEB, 0x28, 0x90, 0x90, 0x90, 0x90 };
    memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 6);
    Log("spinner fix applied (Xbox build: type-8 spurious step neutralized at exe+0x7ed9c5)");
}

static void ApplySpinnerFix() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    if (Exe::xbox) { ApplySpinnerFixXbox(base); return; }
    BYTE* site = base + 0x813bde;
    static const BYTE expect[7] = { 0x80, 0xBF, 0xBD, 0x00, 0x00, 0x00, 0x00 };
    if (memcmp(site, expect, sizeof(expect)) != 0) {
        Log("spinner fix: byte pattern mismatch, skipped");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(site, 7, PAGE_EXECUTE_READWRITE, &old)) {
        Log("spinner fix: VirtualProtect failed");
        return;
    }
    static const BYTE patch[7] = { 0xE9, 0x26, 0x00, 0x00, 0x00, 0x90, 0x90 };
    memcpy(site, patch, 7);
    VirtualProtect(site, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 7);
    Log("spinner fix applied (type-8 spurious step neutralized)");
}

// ---------------- MAX FPS list: the 30..60 filter, taken out in memory ----------------
// The MAX FPS option list's builder keeps only the values 30..60 (exe+0x3330fd: cmp eax,0x1e |
// jb | cmp eax,0x3c | ja +0x16). The `ja`'s distance is zeroed in memory, so an install needs no
// changed exe.
//   0x3330fd: 83 F8 1E  72 32  83 F8 3C  77 16
static void ApplyFpsListFix() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    if (Exe::xbox) {
        // Xbox build: its builder (exe+0x25dd30) adds a value inline in the loop (no call to hook there) and calls
        // the add only when the loop added none (exe+0x25de40, InstallMenuValueHook). So the loop is made to add
        // none: its `ja` past the inline add becomes a `jmp`, and the one remaining call puts the whole list in.
        //   0x25dd9a: 83 F8 1E  0F 82 90 00 00 00  83 FE 3C  77 71
        BYTE* xs = Exe::At(base, 0x3330fd);
        static const BYTE xexpect[13] = { 0x83, 0xF8, 0x1E, 0x0F, 0x82, 0x90, 0x00, 0x00, 0x00, 0x83, 0xFE, 0x3C, 0x77 };
        DWORD xold = 0;
        if (!xs || memcmp(xs, xexpect, sizeof(xexpect)) != 0 || xs[13] != 0x71 ||
            !VirtualProtect(xs + 12, 1, PAGE_EXECUTE_READWRITE, &xold)) {
            Log("max fps list (Xbox build): the builder's loop is not as expected, left as it is");
            return;
        }
        xs[12] = 0xEB;
        VirtualProtect(xs + 12, 1, xold, &xold);
        FlushInstructionCache(GetCurrentProcess(), xs + 12, 1);
        Log("max fps list (Xbox build): the builder's loop adds no value of its own now");
        return;
    }
    BYTE* site = base + 0x3330fd;
    static const BYTE expect[9] = { 0x83, 0xF8, 0x1E, 0x72, 0x32, 0x83, 0xF8, 0x3C, 0x77 };
    if (memcmp(site, expect, sizeof(expect)) != 0) {
        Log("max fps list: byte pattern mismatch, the 30..60 filter is left as it is");
        return;
    }
    if (site[9] == 0x00) {
        Log("max fps list: the 30..60 filter is out already (the exe's file has the patch)");
        return;
    }
    DWORD old = 0;
    if (site[9] != 0x16 || !VirtualProtect(site + 9, 1, PAGE_EXECUTE_READWRITE, &old)) {
        Log("max fps list: the 30..60 filter is not as expected (byte %02x), left as it is", site[9]);
        return;
    }
    site[9] = 0x00;
    VirtualProtect(site + 9, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site + 9, 1);
    Log("max fps list: the 30..60 filter taken out in memory");
}

// ---------------- live MAX FPS value spy (for "0 = uncapped") ----------------
// set_value(manager, key, value) at exe+0x195900 is called by the engine whenever an
// option changes (preview or committed). Trampoline it:
//  - key (edx) == 3: copy the value (r8d) into g_menuFpsValue;
//  - if the call comes from the options-list builder (return address exe+0x333224,
//    i.e. the menu (re)build), the engine's "index = cursor - interval" lookup fails on
//    the custom list and falls back to the last entry. Override it with the current
//    selection (g_menuFpsValue) so the menu opens on the active setting.
// The stub calls HandleMenuFpsSet for key 3 and passes its result on as the value. It also keeps the engine's
// APPLIED max fps (*(manager + 0x30) + 0x1c) equal to the live selection, so "pending == applied" for key 3 and
// choosing a new MAX FPS does not register as a pending settings change (no spurious apply dialog).
static int __fastcall HandleMenuFpsSet(BYTE* manager, int value, void* returnAddr) {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (base && returnAddr == Exe::At(base, 0x333224)) {
        LONG live = InterlockedCompareExchange(&g_menuFpsValue, 0, 0);
        if (live >= 0) value = (int)live;
    }
    InterlockedExchange(&g_menuFpsValue, value);
    if (manager) {
        BYTE* applied = *(BYTE**)(manager + 0x30);
        if (applied) *(int*)(applied + 0x1c) = value;
    }
    return value;
}

static void InstallMenuValueSpy() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    BYTE* site = Exe::At(base, 0x195900);
    static const BYTE steamExpect[15] = { 0x89,0x54,0x24,0x10, 0x55,0x53,0x56,0x57, 0x41,0x56,0x41,0x57, 0x48,0x8b,0xec };
    // (the Xbox build's set_value, exe+0x187ef0, saves rbx first: 19 bytes up to the same mov rbp,rsp, none of them
    // RIP-relative; the applied value is at the same manager +0x30 -> +0x1c)
    static const BYTE xboxExpect[19] = { 0x48,0x89,0x5c,0x24,0x20, 0x89,0x54,0x24,0x10, 0x55,0x56,0x57, 0x41,0x56,0x41,0x57,
                                         0x48,0x8b,0xec };
    const BYTE* expect = Exe::xbox ? xboxExpect : steamExpect;
    const int stolen = Exe::xbox ? (int)sizeof(xboxExpect) : (int)sizeof(steamExpect);
    if (!site || memcmp(site, expect, stolen) != 0) {
        Log("menu value spy: pattern mismatch, skipped");
        return;
    }
    BYTE* stub = nullptr;
    for (INT64 delta = 0x1000000; delta < 0x70000000 && !stub; delta += 0x1000000) {
        stub = (BYTE*)VirtualAlloc(base + delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!stub) stub = (BYTE*)VirtualAlloc(base - delta, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (!stub) { Log("menu value spy: no stub allocation"); return; }
    BYTE* p = stub;
    *p++ = 0x83; *p++ = 0xFA; *p++ = 0x03;             // cmp edx, 3
    BYTE* jne1 = p; *p++ = 0x0F; *p++ = 0x85; p += 4;  // jne near_skip
    // Call HandleMenuFpsSet(rcx=manager, edx=r8d, r8=returnAddr) preserving rcx, rdx, r9,
    // with 16-byte stack alignment at the call (entry rsp is 16k+8; 3 pushes -> 16k-16) and 32-byte shadow space.
    *p++ = 0x4C; *p++ = 0x8B; *p++ = 0x14; *p++ = 0x24; // mov r10, [rsp]
    *p++ = 0x51;                                         // push rcx
    *p++ = 0x52;                                         // push rdx
    *p++ = 0x41; *p++ = 0x51;                            // push r9
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xEC; *p++ = 0x20; // sub rsp, 0x20
    *p++ = 0x44; *p++ = 0x89; *p++ = 0xC2;              // mov edx, r8d
    *p++ = 0x4D; *p++ = 0x89; *p++ = 0xD0;              // mov r8, r10
    *p++ = 0x48; *p++ = 0xB8; *(UINT64*)p = (UINT64)&HandleMenuFpsSet; p += 8;  // mov rax, &HandleMenuFpsSet
    *p++ = 0xFF; *p++ = 0xD0;                            // call rax
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xC4; *p++ = 0x20; // add rsp, 0x20
    *p++ = 0x41; *p++ = 0x59;                            // pop r9
    *p++ = 0x5A;                                         // pop rdx
    *p++ = 0x59;                                         // pop rcx
    *p++ = 0x41; *p++ = 0x89; *p++ = 0xC0;              // mov r8d, eax
    BYTE* near_skip = p;
    memcpy(p, expect, stolen); p += stolen;            // original prologue
    *p++ = 0x49; *p++ = 0xBB; *(UINT64*)p = (UINT64)(site + stolen); p += 8;  // mov r11, back
    *p++ = 0x41; *p++ = 0xFF; *p++ = 0xE3;             // jmp r11
    *(INT32*)(jne1 + 2) = (INT32)(near_skip - (jne1 + 6));
    DWORD old = 0;
    if (VirtualProtect(site, stolen, PAGE_EXECUTE_READWRITE, &old)) {
        site[0] = 0x48; site[1] = 0xB8;
        *(UINT64*)(site + 2) = (UINT64)stub;
        site[10] = 0xFF; site[11] = 0xE0;
        for (int i = 12; i < stolen; i++) site[i] = 0x90;
        VirtualProtect(site, stolen, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, stolen);
        Log("menu value spy installed (0 = uncapped works)");
    } else {
        Log("menu value spy: VirtualProtect failed");
    }
}

#include "keyboard_fix.h"
#include "sound_freeze.h"
#include "sound_callback.h"       // sound-finished script callbacks on the game's stepped clock
#include "device_poll.h"         // DirectInput HID scan only on device arrival/removal
#include "sound_device_fix.h"     // sound output made again only when the default playback device changes
#include "sound_pitch_fix.h"      // a looping sound back in earshot keeps its pitch
#include "title_wait.h"           // the start screen's wait loop checks every 1 ms, not every 1/30 s
#include "button_icons.h"        // a pad Steam had not named when the game asked is asked again (button icons)
#include "turn_owner.h"          // same-update turning tie-breaker and deferred turning updates
#include "lookat_probe.h"        // preserve yaw on vertical look-at directions
#include "island_link_fix.h"      // no freeze when a touch takes a body out in mid-step (fire bowls)
#include "walk_order.h"          // deterministic address-sorted behavior state walk
#include "file_queue_fix.h"      // rare start crash: the level loader used a message that was not there yet
#include "network_pool.h"        // raise MP_NETWORK pool from 4820 to 8192 KiB
#include "leaderboard_entries.h" // fix leaderboard entry list ownership leak
#include "drop_shadow_fix.h"     // Crash's round drop shadow kept after a time-trial restart
#include "tally_jump_fix.h"      // keyboard Jump speeds up the Crash 1 level-end crate drop
#include "fall_sound_fix.h"      // a looping sound restarted at its own stop ends with the stop (falling wind)
#include "vfx_model_spawn_fix.h" // newly spawned VFX models run their first update even at dt=0
#include "sim_tick.h"

// ---------------- deferred hook installation (after Steam DRM decryption) ----------------
// Steam's wrapper decrypts the executable's .text section at entry (after DllMain returns).
// Exe patches and hooks are installed on the first CreateDXGIFactory* (or Present) call once Exe::CodeInPlace passes.
static volatile LONG g_lateState = 0;                   // 0 not yet, 1 being done, 2 done
static void LateInstall(const char* from) {
    if (!(Exe::steam || Exe::xbox) || g_lateState == 2 || InterlockedCompareExchange(&g_lateState, 1, 0) != 0) return;
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || !Exe::CodeInPlace(base)) {
        static volatile LONG told = 0;
        if (InterlockedIncrement(&told) <= 5) Log("exe: its code is not in place yet (%s): the pieces wait", from);
        InterlockedExchange(&g_lateState, 0);
        return;
    }
    Log("exe: its code is in place (%s): the pieces go in", from);
    if (Exe::xbox) {
        // Xbox build: every piece, in the same order as on Steam; each checks its own Xbox sites (the pairs in
        // xbox_addrs.inc; where the Xbox compiler inlined or reordered code, the piece has its own Xbox guard and patch).
        FileQueueFix::Patch(from);
        IslandLinkFix::Install();       // (Xbox: the links at 0x11500f9 and 0x115018c)
        UnwrittenBufferFix::Install();  // (Xbox: the buffers' maker 0xabe8a0)
        InstallSleepHook();
        ApplySpinnerFix();              // (Xbox: the type-8 case at 0x7ed9c5)
        ApplyFpsListFix();
        InstallMenuValueSpy();
        KeyboardFix::Install();         // (Xbox: import 0x137e938, refresh 0xb3f0e4 (rdi), poll slot 0x16fa510)
        SoundFreeze::Install();
        SoundCallback::Install();       // (Xbox: the poll's sound system in r14, the start's in r12)
        FallSoundFix::Install();        // (Xbox: the same bug in 0x21b6d0, its dead-instance path at 0x21b955)
        DevicePoll::Install();
        SoundPitchFix::Install();       // (Xbox: the return inlined in the update, 0xa03889; the pitch call 0xa01406)
        SoundDeviceFix::Install();      // (Xbox: the check 0xe8ecd0, import slots 0x137ead0 / 0x137eaf0)
        TitleWait::Install();           // (Xbox: the loop 0x19c5c0, its load 0x19c729)
        ButtonIcons::Install();         // (Xbox: no Steam: logs, installs nothing)
        TurnOwner::Install();           // (Xbox: the claim inlined in the handler's enter 0x327580, finished at 0x327688)
        WalkOrder::Install();           // (Xbox: passes 2 / 3 begin and next inlined in the walk 0x327910: 4 sites)
        LookAtProbe::Install();         // (Xbox: 0x455340)
        LeaderboardEntries::Install();
        DropShadowFix::Install();
        TallyJumpFix::Install();
        VfxModelSpawnFix::Install();    // (Xbox: CVfxDrawModelOperator::update 0x206d90, zero-dt jae at 0x206dca)
        SimTick::Install();             // (its addresses through Exe::AtZ, its engine vcalls through Exe::Slot; Xbox: the
                                        // camera shake's loop and the animation request inlined, hooked at their calls)
        HudSheets::Install();
        CausticSheet::Install();
        SheetLaunch::Start();
        Log("xbox: all patches installed");
        InterlockedExchange(&g_lateState, 2);
        return;
    }
    FileQueueFix::Patch(from);
    IslandLinkFix::Install();
    UnwrittenBufferFix::Install();
    InstallSleepHook();
    ApplySpinnerFix();
    ApplyFpsListFix();
    InstallMenuValueSpy();
    KeyboardFix::Install();
    SoundFreeze::Install();
    SoundCallback::Install();
    FallSoundFix::Install();
    DevicePoll::Install();
    SoundPitchFix::Install();
    SoundDeviceFix::Install();
    TitleWait::Install();
    ButtonIcons::Install();
    TurnOwner::Install();
    WalkOrder::Install();
    LookAtProbe::Install();
    LeaderboardEntries::Install();
    DropShadowFix::Install();
    TallyJumpFix::Install();
    VfxModelSpawnFix::Install();
    SimTick::Install();
    HudSheets::Install();
    CausticSheet::Install();
    SheetLaunch::Start();
    InterlockedExchange(&g_lateState, 2);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        g_selfModule = hinst;
        // All runtime files (including the log, fix.log) live in FIX_FOLDER beside dxgi.dll. The paths are UTF-8 (see
        // FixOpen). When the folder's path is too long for every name the fix puts in it, the fix keeps no files at all.
        {
            wchar_t self[MAX_PATH];
            DWORD n = GetModuleFileNameW(hinst, self, MAX_PATH);
            wchar_t* slash = n && n < MAX_PATH ? wcsrchr(self, L'\\') : nullptr;
            char folder[MAX_PATH * 3] = "";
            if (slash) {
                slash[1] = 0;
                int bytes = WideCharToMultiByte(CP_UTF8, 0, self, -1, folder, sizeof(folder), nullptr, nullptr);   // (with its 0)
                if (bytes > 0 && (size_t)bytes + strlen(FIX_FOLDER) + 1 + kLongestFixName < MAX_PATH) {
                    strcpy_s(g_logPath, folder);
                    strcat_s(g_logPath, FIX_FOLDER);
                    FixMakeFolder(g_logPath);
                    strcat_s(g_logPath, "\\fix.log");
                }
            }
        }
        {   // rotate the log once it exceeds 4 MB
            wchar_t w[MAX_PATH];
            WIN32_FILE_ATTRIBUTE_DATA d;
            if (FixWide(g_logPath, w, MAX_PATH) && GetFileAttributesExW(w, GetFileExInfoStandard, &d) &&
                (d.nFileSizeHigh || d.nFileSizeLow > 4u * 1024 * 1024))
                DeleteFileW(w);
        }
        Log("---- fix loaded (Unofficial PC Patch " FIX_VERSION ", built " __DATE__ " " __TIME__ ") ----");
        LoadReal();
        if (!g_real) { Log("failed to load real dxgi.dll"); return FALSE; }
        Exe::Init();
        if (Exe::steam || Exe::xbox) {      // (an unknown version: nothing but fix.log, which says why)
            if (g_logPath[0]) {
                strcpy_s(g_lastCapPath, g_logPath);
                char* s4 = strrchr(g_lastCapPath, '\\');
                if (s4) *(s4 + 1) = 0;
                strcat_s(g_lastCapPath, "maxfps_last.txt");
            }
            LoadSettings();                 // (settings.txt: Uncapped Physics, FPS Counter, MAX FPS choices; read once here)
            LoadLastMenuFps();
            FitRememberedFpsToList();
            RaiseTimerResolution();
            NetworkPool::Install();         // installed in DllMain because pools initialize before DXGI factory creation
                                            // (it uses no exe address: the Xbox build's MemoryConfiguration.igz is
                                            // the same as Steam's)
        }
        pCreateDXGIFactory = (PFN_CreateDXGIFactory)GetProcAddress(g_real, "CreateDXGIFactory");
        pCreateDXGIFactory1 = (PFN_CreateDXGIFactory1)GetProcAddress(g_real, "CreateDXGIFactory1");
        pCreateDXGIFactory2 = (PFN_CreateDXGIFactory2)GetProcAddress(g_real, "CreateDXGIFactory2");
        Log("real dxgi loaded");
    }
    return TRUE;
}
