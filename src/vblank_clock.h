// The game's monitor's own beat (its vertical blanks), for MAX FPS caps that are a whole fraction of its refresh rate
// (30 on 60 Hz, 60 on 120 / 240 / 480 Hz): each picture should stay exactly n refreshes. The QPC limiter's clock never
// matches the monitor's exactly (a "60 Hz" monitor runs at 59.95 or 60.01), so with it the presents drift against the
// refreshes and every so often a picture stays one refresh more or less (30 on a 59.95 Hz monitor: a pair of slips
// every ~20 s). The unmodified game asks DXGI for "every n-th refresh" (sync interval n), but that is unreliable here:
// 60 on 120 Hz with interval 2 skipped pictures and slipped more, 120 on 480 Hz with interval 4 ran at 98 FPS. Again
// on the flip-model swap chain: interval 2 even only in borderless and exclusive fullscreen, 3 and 4 there held each
// picture 5 refreshes, and a window ignores any interval above 1.
// So a thread of the fix waits for each vertical blank of the game's monitor (D3DKMTWaitForVerticalBlankEvent, as a
// browser does for its own frames), measures the refresh period over the last ~8.5 s of refreshes and keeps a smoothed
// time of the beat; PresentPacing (BeatPace) then lets each present go a tenth of a refresh after the refresh before
// the one it is meant for, n refreshes after the one before, and presents it with interval 1, so it lands on that
// refresh.
// The beat is used only while it is steady (the wake-up times within a sixth of a refresh of the grid, the period
// within 3 % of the rate Windows reports, at most one wake-up in ten missing a refresh) and not faster than n x the
// cap allows (refresh / n at most 0.2 % above the cap): a variable-refresh monitor (G-Sync / FreeSync) has no steady
// beat while the game sets its pace, and there the QPC limiter is exactly right. The measurement starts afresh when
// the reported rate changes (exclusive fullscreen switches the monitor's mode: 480 -> 120 Hz would otherwise read as
// 480 Hz with three wake-ups in four missed), and when the lock is lost: 20 wake-ups in a row off the grid (the wake-up
// timing stepped by about half a refresh: the grid would never catch it) or 1 s without a steady beat. Not steady, not
// found, or the cap not a whole fraction: the QPC limiter, as before.
namespace VblankClock {

typedef UINT KmtHandle;
struct KmtOpenFromHdc { HDC hDc; KmtHandle hAdapter; LUID adapterLuid; UINT vidPnSourceId; };
struct KmtWaitVblank { KmtHandle hAdapter; KmtHandle hDevice; UINT vidPnSourceId; };
struct KmtCloseAdapter { KmtHandle hAdapter; };
typedef LONG(APIENTRY* PFN_KmtOpen)(KmtOpenFromHdc*);
typedef LONG(APIENTRY* PFN_KmtWait)(const KmtWaitVblank*);
typedef LONG(APIENTRY* PFN_KmtClose)(const KmtCloseAdapter*);
typedef HDC(WINAPI* PFN_CreateDCA)(LPCSTR, LPCSTR, LPCSTR, const DEVMODEA*);
typedef BOOL(WINAPI* PFN_DeleteDC)(HDC);

static SRWLOCK lock = SRWLOCK_INIT;           // the fields below, between the pacing (the game's present) and the thread
static char wantDevice[CCHDEVICENAME + 1] = "";  // the game's monitor ("" = the primary)
static double nominalQpc = 0.0;               // one refresh at the rate Windows reports, QPC units
static LONGLONG beatQpc = 0;                  // a recent beat (smoothed wake-up time of a vertical blank)
static double periodQpc = 0.0;                // the measured refresh period, QPC units
static bool steady = false;
static volatile LONG wanted = 0;              // 1 while a whole-fraction cap would pace by the beat
static volatile LONG started = 0;
static HANDLE wake = nullptr;

static DWORD WINAPI Loop(void*) {
    HMODULE gdi = GetModuleHandleA("gdi32.dll");
    if (!gdi) gdi = LoadLibraryA("gdi32.dll");
    PFN_KmtOpen open = gdi ? (PFN_KmtOpen)GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc") : nullptr;
    PFN_KmtWait waitBlank = gdi ? (PFN_KmtWait)GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent") : nullptr;
    PFN_KmtClose close = gdi ? (PFN_KmtClose)GetProcAddress(gdi, "D3DKMTCloseAdapter") : nullptr;
    PFN_CreateDCA createDc = gdi ? (PFN_CreateDCA)GetProcAddress(gdi, "CreateDCA") : nullptr;
    PFN_DeleteDC deleteDc = gdi ? (PFN_DeleteDC)GetProcAddress(gdi, "DeleteDC") : nullptr;
    if (!open || !waitBlank || !close || !createDc || !deleteDc) {
        Log("vblank clock: the monitor's beat cannot be read here (gdi32 functions missing): whole-fraction caps keep "
            "the QPC limiter");
        return 0;
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);   // (its wake-up time is the measurement)
    const int kMaxRing = 4800;                        // (the ring: ~8.5 s of refreshes, 512 at 60 Hz, 4080 at 480 Hz)
    const int kEnds = 16;                             // (the period between the means of its 16 oldest and 16 newest)
    static double ringT[kMaxRing];
    static LONGLONG ringM[kMaxRing];
    int ring = 512;
    char opened[CCHDEVICENAME + 1] = "\x01";   // (no monitor yet)
    KmtHandle adapter = 0;
    UINT source = 0;
    int count = 0, head = 0, told = 0;
    double pred = 0.0, period = 0.0, errSq = 0.0, skips = 0.0, measuredNominal = 0.0;
    int offGrid = 0, unsteady = 0;
    LONGLONG m = 0;
    bool wasSteady = false;
    for (;;) {
        if (!InterlockedCompareExchange(&wanted, 0, 0)) {
            AcquireSRWLockExclusive(&lock);
            steady = false;
            ReleaseSRWLockExclusive(&lock);
            count = 0;
            wasSteady = false;
            WaitForSingleObject(wake, 1000);
            continue;
        }
        char device[CCHDEVICENAME + 1];
        double nominal;
        AcquireSRWLockShared(&lock);
        strcpy_s(device, wantDevice);
        nominal = nominalQpc;
        ReleaseSRWLockShared(&lock);
        if (strcmp(device, opened) != 0) {
            if (adapter) { KmtCloseAdapter c = { adapter }; close(&c); adapter = 0; }
            HDC dc = device[0] ? createDc(nullptr, device, nullptr, nullptr) : createDc("DISPLAY", nullptr, nullptr, nullptr);
            KmtOpenFromHdc o = {};
            o.hDc = dc;
            const LONG status = dc ? open(&o) : -1;
            if (dc) deleteDc(dc);
            strcpy_s(opened, device);
            count = 0;
            if (status != 0) {
                if (told < 20) { told++; Log("vblank clock: monitor %s not opened (0x%08lx)", device[0] ? device : "primary", status); }
            } else {
                adapter = o.hAdapter;
                source = o.vidPnSourceId;
                if (told < 20) { told++; Log("vblank clock: listening to monitor %s", device[0] ? device : "primary"); }
            }
        }
        if (!adapter || nominal <= 0.0) { Sleep(250); continue; }
        if (fabs(nominal - measuredNominal) > 0.01 * nominal) {   // (the reported rate changed: measure afresh)
            measuredNominal = nominal;
            count = 0;
            wasSteady = false;
            AcquireSRWLockExclusive(&lock);
            steady = false;
            ReleaseSRWLockExclusive(&lock);
        }
        KmtWaitVblank w = { adapter, 0, source };
        if (waitBlank(&w) != 0) {
            AcquireSRWLockExclusive(&lock);
            steady = false;                            // (no beat while it cannot be read)
            ReleaseSRWLockExclusive(&lock);
            count = 0;
            wasSteady = false;
            if (adapter) { KmtCloseAdapter c = { adapter }; close(&c); adapter = 0; }
            strcpy_s(opened, "\x01");                  // (open it again)
            Sleep(100);
            continue;
        }
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double t = (double)now.QuadPart;
        if (count == 0) {
            pred = t; period = nominal; errSq = 0.0; skips = 0.0; m = 0; offGrid = 0; unsteady = 0;
            ring = (int)(8.5 * (double)g_qpcFreqCap / nominal);
            if (ring < 512) ring = 512;
            if (ring > kMaxRing) ring = kMaxRing;
            ringT[0] = t; ringM[0] = 0; head = 1; count = 1;
            continue;
        }
        double k = floor((t - pred) / period + 0.5);   // (a missed wake-up = more than one refresh since the last)
        if (k < 1.0) k = 1.0;
        const double predicted = pred + k * period;
        const double err = t - predicted;
        m += (LONGLONG)k;
        skips = skips * 0.97 + (k > 1.0 ? 0.03 : 0.0);
        if (fabs(err) < 0.4 * period) {               // (a wake-up far off the grid is not used)
            offGrid = 0;
            pred = predicted + 0.1 * err;
            ringT[head] = t; ringM[head] = m;
            head = (head + 1) % ring;
            if (count < ring) count++;
            if (count >= 60) {                         // (the means of both ends: one late wake-up moves it 16 x less)
                const int oldest = count < ring ? 0 : head, ends = count >= 4 * kEnds ? kEnds : 1;
                double t0 = 0.0, t1 = 0.0, m0 = 0.0, m1 = 0.0;
                for (int i = 0; i < ends; i++) {
                    const int a = (oldest + i) % ring, z = (head + ring - 1 - i) % ring;
                    t0 += ringT[a]; m0 += (double)ringM[a];
                    t1 += ringT[z]; m1 += (double)ringM[z];
                }
                if (m1 > m0) period = (t1 - t0) / (m1 - m0);
            }
        } else {
            offGrid++;
            pred = predicted;
        }
        errSq = errSq * 0.97 + (err * err < period * period ? err * err : period * period) * 0.03;
        const double rms = sqrt(errSq);
        const bool nowSteady = count >= 120 && fabs(period - nominal) < 0.03 * nominal && skips < 0.1 &&
                               rms < (wasSteady ? 0.25 : 0.17) * period;
        if (nowSteady != wasSteady && told < 40) {
            told++;
            Log("vblank clock: %s (period %.4f ms, wake-up spread %.3f ms, missed %.0f %%)", nowSteady ? "steady" : "not steady",
                period * 1000.0 / (double)g_qpcFreqCap, rms * 1000.0 / (double)g_qpcFreqCap, skips * 100.0);
        }
        wasSteady = nowSteady;
        unsteady = nowSteady ? 0 : unsteady + 1;
        if (offGrid >= 20 || (count >= 120 && (double)unsteady * period > (double)g_qpcFreqCap)) {
            count = 0;                                 // (the lock is lost: measure afresh)
            wasSteady = false;
            if (told < 40) { told++; Log("vblank clock: lock lost, measuring afresh"); }
        }
        AcquireSRWLockExclusive(&lock);
        beatQpc = (LONGLONG)pred;
        periodQpc = period;
        steady = nowSteady && count > 0;
        ReleaseSRWLockExclusive(&lock);
    }
}

// Each present: on = the cap is a whole fraction of the refresh rate (the beat would pace it), or a cap of 20..60 at
// the refresh rate (its period sets the game's steps). Starts the thread the first time; the monitor is looked up once
// a second.
static void Want(bool on, int refresh) {
    if (!on) {
        if (InterlockedCompareExchange(&wanted, 0, 0)) InterlockedExchange(&wanted, 0);
        return;
    }
    if (!g_qpcFreqCap) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpcFreqCap = f.QuadPart; }
    static ULONGLONG lookedAt = 0;
    static int lastRefresh = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (!lookedAt || nowMs - lookedAt >= 1000 || refresh != lastRefresh) {
        lookedAt = nowMs;
        lastRefresh = refresh;
        char device[CCHDEVICENAME + 1];
        GameMonitor(device, sizeof(device));
        const double nominal = (double)g_qpcFreqCap / (double)refresh;
        AcquireSRWLockExclusive(&lock);
        if (strcmp(device, wantDevice) != 0 || nominal != nominalQpc) {
            strcpy_s(wantDevice, device);
            nominalQpc = nominal;
            steady = false;
        }
        ReleaseSRWLockExclusive(&lock);
    }
    if (InterlockedCompareExchange(&started, 1, 0) == 0) {
        wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        HANDLE thread = CreateThread(nullptr, 0, Loop, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
        else Log("vblank clock: thread not started (%lu)", GetLastError());
    }
    if (!InterlockedCompareExchange(&wanted, 0, 0)) {
        InterlockedExchange(&wanted, 1);
        if (wake) SetEvent(wake);
    }
}

static bool Get(LONGLONG* beat, double* period) {
    AcquireSRWLockShared(&lock);
    const bool ok = steady;
    *beat = beatQpc;
    *period = periodQpc;
    ReleaseSRWLockShared(&lock);
    return ok;
}

}  // namespace VblankClock
