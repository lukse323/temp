// Launch-time synthesis of missing HUD and caustic DDS sheets from the game's .pak archives.
// Runs on one below-normal background thread so sheets are cached on disk before the first level loads.
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iga_pak.h"

namespace SheetLaunch {

struct HudSpec {
    const char* file;
    const wchar_t* pak;
    const char* pakLog;
    const char* igzTail;
    unsigned pw, ph, used, origGrid, cols, rows, times, px;
    float flowUnit;
};

static const HudSpec kHudSpecs[2] = {
    { "wumpa_x17.dds", L"juicedomain_permanent.pak", "juicedomain_permanent.pak", "wumpa_filmstrip`png,111.igz", 2048, 2048, 59, 8, 32, 32, 17, 192, 0.25f },
    { "box1_x17.dds",  L"juicedomain_permanent.pak", "juicedomain_permanent.pak", "box1`PNG,111.igz",            2048, 2048, 59, 8, 32, 32, 17, 192, 0.5f  },
};

static const wchar_t* kCausticPak = L"L302_UnderPressure.pak";
static const char* kCausticPakLog = "L302_UnderPressure.pak";
static const char* kCausticTail = "causticAmbient32.igz";

static unsigned long long Fnv64(const unsigned char* p, size_t n) {
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static bool WriteAtomic(const char* path, const unsigned char* data, size_t size, char* why, size_t whySize) {
    if (FixWriteWhole(path, data, size)) return true;  // (a .tmp of this process, then moved over the file)
    sprintf_s(why, whySize, "could not write %s", path);
    return false;
}

static double ElapsedMs(LARGE_INTEGER t0) {
    LARGE_INTEGER t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t1);
    return (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
}

// Build one HUD DDS sheet from its archive mip 0 and write it to outDir.
// If overwrite is false and the output file already exists, sets *skippedOut = true and returns true.
static bool MakeHudFromPak(const wchar_t* archivesDir, const char* outDir, const HudSpec& s, bool overwrite,
                           double* msOut, bool* skippedOut, char* why, size_t whySize) {
    if (msOut) *msOut = 0.0;
    if (skippedOut) *skippedOut = false;
    char outPath[MAX_PATH];
    sprintf_s(outPath, "%s%s", outDir, s.file);
    if (!overwrite && GetFileAttributesA(outPath) != INVALID_FILE_ATTRIBUTES) {
        if (skippedOut) *skippedOut = true;
        return true;
    }
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    wchar_t pakPath[MAX_PATH];
    if (_snwprintf_s(pakPath, _TRUNCATE, L"%s\\%s", archivesDir, s.pak) < 0) {   // (a game folder path too long)
        sprintf_s(why, whySize, "the archive's path is too long");
        return false;
    }
    IgaPak::Pak pak;
    if (!IgaPak::Open(pakPath, pak, why, whySize)) return false;
    const size_t mip0Bytes = (size_t)(s.pw / 4) * (s.ph / 4) * 16;
    unsigned char* mip0 = IgaPak::ReadIgzMip0(pak, s.igzTail, mip0Bytes, mip0Bytes, nullptr, why, whySize);
    if (!mip0) return false;
    size_t total = 0, levelAt[16];
    unsigned levels = 0, W = 0, H = 0;
    char makeWhy[160] = "";
    unsigned char* dds = SheetMake::MakeSheet(mip0, s.pw, s.ph, s.used, s.origGrid, s.cols, s.rows, s.times, s.px,
                                              s.flowUnit, &total, &levels, levelAt, &W, &H, makeWhy);
    free(mip0);
    if (!dds) { sprintf_s(why, whySize, "%s", makeWhy); return false; }
    bool ok = WriteAtomic(outPath, dds, total, why, whySize);
    free(dds);
    if (msOut) *msOut = ElapsedMs(t0);
    return ok;
}

// Build the caustic BC7 DDS sheet from L302_UnderPressure.pak mip 0 and write causticAmbient32_x16_<hash>.dds to outDir.
static bool MakeCausticFromPak(const wchar_t* archivesDir, const char* outDir, bool overwrite,
                               char* outName, size_t outNameSize, double* msOut, bool* skippedOut, char* why, size_t whySize) {
    if (msOut) *msOut = 0.0;
    if (skippedOut) *skippedOut = false;
    if (outName && outNameSize) outName[0] = 0;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    wchar_t pakPath[MAX_PATH];
    if (_snwprintf_s(pakPath, _TRUNCATE, L"%s\\%s", archivesDir, kCausticPak) < 0) {   // (a game folder path too long)
        sprintf_s(why, whySize, "the archive's path is too long");
        return false;
    }
    IgaPak::Pak pak;
    if (!IgaPak::Open(pakPath, pak, why, whySize)) return false;
    const size_t mip0Bytes = (size_t)(2048 / 4) * (1024 / 4) * 8;
    unsigned char* mip0 = IgaPak::ReadIgzMip0(pak, kCausticTail, mip0Bytes, mip0Bytes, nullptr, why, whySize);
    if (!mip0) return false;
    const unsigned long long hash = Fnv64(mip0, mip0Bytes);
    const unsigned hash32 = (unsigned)(hash ^ (hash >> 32));
    char name[64];
    sprintf_s(name, "causticAmbient32_x16_%08x.dds", hash32);
    if (outName && outNameSize) strcpy_s(outName, outNameSize, name);
    char outPath[MAX_PATH];
    sprintf_s(outPath, "%s%s", outDir, name);
    if (!overwrite && GetFileAttributesA(outPath) != INVALID_FILE_ATTRIBUTES) {
        free(mip0);
        if (skippedOut) *skippedOut = true;
        return true;
    }
    size_t total = 0, levelAt[16];
    unsigned levels = 0, W = 0, H = 0;
    char makeWhy[160] = "";
    unsigned char* dds = CausticMake::MakeSheet(mip0, 2048, 1024, 16, 16, 16, 98u, &total, &levels, levelAt, &W, &H, makeWhy);
    free(mip0);
    if (!dds) { sprintf_s(why, whySize, "%s", makeWhy); return false; }
    bool ok = WriteAtomic(outPath, dds, total, why, whySize);
    free(dds);
    if (msOut) *msOut = ElapsedMs(t0);
    return ok;
}

static volatile LONG started = 0;

static DWORD WINAPI Worker(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // (CPU, disk, memory below the game)
    wchar_t archivesDir[MAX_PATH] = L"";
    DWORD n = GetModuleFileNameW(nullptr, archivesDir, MAX_PATH);
    wchar_t* slash = n && n < MAX_PATH ? wcsrchr(archivesDir, L'\\') : nullptr;
    if (slash && wcslen(archivesDir) + 9 < MAX_PATH) { slash[1] = 0; wcscat_s(archivesDir, L"archives"); }
    else archivesDir[0] = 0;                            // (no folder: the archives are not found, the sheets fall back)

    char outDir[MAX_PATH] = "";
    strcpy_s(outDir, g_logPath);
    char* aSlash = strrchr(outDir, '\\');
    if (aSlash) *(aSlash + 1) = 0;
    strcat_s(outDir, SHEET_DIR);
    if (SHEET_DIR[0]) FixMakeFolder(outDir);

    if (HudSheets::usable) {
        for (int s = 0; s < 2; s++) {
            double ms = 0.0;
            bool skipped = false;
            char why[192] = "";
            bool ok = MakeHudFromPak(archivesDir, outDir, kHudSpecs[s], false, &ms, &skipped, why, sizeof(why));
            if (ok && !skipped)
                Log("hud sheets: %s made at launch from %s in %.0f ms", kHudSpecs[s].file, kHudSpecs[s].pakLog, ms);
            else if (!ok)
                Log("hud sheets: %s not made at launch from %s (%s); will fall back in level", kHudSpecs[s].file, kHudSpecs[s].pakLog, why);
            if (HudSheets::launchDone[s]) SetEvent(HudSheets::launchDone[s]);
        }
    }
    if (CausticSheet::usable) {
        char name[64] = "";
        double ms = 0.0;
        bool skipped = false;
        char why[192] = "";
        bool ok = MakeCausticFromPak(archivesDir, outDir, false, name, sizeof(name), &ms, &skipped, why, sizeof(why));
        if (ok && !skipped)
            Log("caustic sheet: %s made at launch from %s in %.0f ms", name, kCausticPakLog, ms);
        else if (!ok)
            Log("caustic sheet: not made at launch from %s (%s); will fall back in level", kCausticPakLog, why);
        if (CausticSheet::launchDone) SetEvent(CausticSheet::launchDone);
    }
    return 0;
}

// Start the single launch-time sheet generation thread once on a supported game version.
static void Start() {
    if (!HudSheets::usable && !CausticSheet::usable) return;
    if (InterlockedCompareExchange(&started, 1, 0) != 0) return;
    if (HudSheets::usable) {
        for (int s = 0; s < 2; s++)
            HudSheets::launchDone[s] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (CausticSheet::usable)
        CausticSheet::launchDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE th = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    if (th) {
        CloseHandle(th);
    } else {
        for (int s = 0; s < 2; s++)
            if (HudSheets::launchDone[s]) SetEvent(HudSheets::launchDone[s]);
        if (CausticSheet::launchDone) SetEvent(CausticSheet::launchDone);
        Log("sheet launch: no thread, falling back to in-level generation");
    }
}

}  // namespace SheetLaunch
