// ---------------- high-framerate interpolated HUD sprite sheets ----------------
// Replaces the low-framerate HUD flipbooks for the spinning Wumpa fruit (ui/Crash/wumpa_filmstrip.png, 8x8 DXT5,
// 59 used cells at 40 Hz) and the spinning "?" crate (ui/Crash/box1.PNG, 8x8 DXT5, 60 cells where cell 59 duplicates
// cell 0 = 59 distinct frames at 24 Hz) with 17x motion-interpolated 32x32 DXT5 sheets generated at launch from the
// game's .pak archives (sheet_launch.h, with GPU texture readback fallback; optical flow computed in memory by
// flow_dis.h) and cached as DDS in SHEET_DIR (fix\).
//
// Two runtime structures are updated per sheet:
// 1. Animation parameters:
//    - Wumpa fruit (igVfxAnimatedFrame, advanced in exe+0xaae950, UV computed in exe+0xaa0710): embedded at +0x58
//      inside igVfxDrawSpriteOperator (whose material reference at +0x28 -> +0x28 names the texture at +0xd0 or
//      +0x88). Fields: rate float (+0x14, multiplied by signed byte +0x1a), rows (+0x68), cols (+0x69), range flag
//      (+0x118), first (+0x11c), last (+0x120). Rate and range are scaled by sheet.times and grid set to 32x32.
//    - "?" crate (igVfxTextureTransformFilmstripOperator in crash_crate_ui, evaluated in exe+0xa8e190): found via
//      its enclosing igObjectDirectory (+0x28 object list) alongside the material naming the texture. Fields: flags
//      (+0x18; bit 2 = loop fraction, bit 3 = round to count-1), rows (+0x74), cols (+0x75), range flag (+0x76),
//      first (+0x78), last (+0x7c). Setting range to 0..used*times (rounded, so the trailing duplicate of cell 0
//      closes the loop) or 0..used*times-1 (unrounded) preserves rotation speed without altering curve rate.
// 2. Texture/SRV swap:
//    - igImage2 (name +0x10) -> helper (+0x50) -> D3D11 record (+0x10) holds ID3D11Texture2D* (+0x00) and
//      ID3D11ShaderResourceView* (+0x10). Both pointers are swapped with AddRef'd replacement resources.
//
// Background scan locates candidate objects by vtable pointer (read-only); the game thread re-validates and applies
// edits. Guarded by grid-read instruction checks at exe+0xaae9cb (igVfxAnimatedFrame) and exe+0xa8e25b (filmstrip).
namespace HudSheets {

struct Sheet {
    const char* image;              // the igImage2's name
    const char* texture;            // part of the texture's name as the materials hold it
    const char* file;               // cached DDS filename inside SHEET_DIR (generated from the game's texture if absent)
    float flowUnit;                 // quantized flow step in original cell pixels
    UINT cols, rows;                // the new sheet's grid
    UINT used, times;               // distinct pictures of the original's turn; the new pictures per original step
    UINT px;                        // the new sheet's cell side
    bool strip;                     // its settings are filmstrip operators (found through their file's directory)
    // what was found and done
    BYTE* frames[8];
    int frameCount;
    float oldRate[8];
    BYTE oldGrid[8][2];
    BYTE oldRange[8];
    UINT32 oldFirst[8], oldLast[8];
    BYTE* strips[4];
    int stripCount;
    BYTE stripOld[4][12];           // +0x74 .. +0x7f as found
    BYTE* record;
    void* oldTexture;
    void* oldView;
    ID3D11Texture2D* newTexture;
    ID3D11ShaderResourceView* newView;
    bool applied, failed;
};

static Sheet sheets[] = {
    // 32x32 power-of-two grids ensure exact half-precision UV cell coordinates (1/32 is exact in fp16).
    { "_wumpa_filmstrip", "wumpa_filmstrip", "wumpa_x17.dds", 0.25f, 32, 32, 59, 17, 192, false },    // 40 Hz * 17 = 680 Hz; 59 distinct frames (0..58)
    { "_box1", "crash\\box1.", "box1_x17.dds", 0.5f, 32, 32, 59, 17, 192, true },                      // 24 Hz * 17 = 408 Hz
};
static const int kSheets = sizeof(sheets) / sizeof(sheets[0]);

static BYTE* base = nullptr;
static ID3D11Device* device = nullptr;
static char folder[MAX_PATH] = { 0 };
static HANDLE wake = nullptr;
static HANDLE launchDone[kSheets] = { nullptr };
static volatile LONG scanDone = 0;
static bool scanning = false, usable = false;
static bool stripUsable = false;
static volatile LONG wantedSheets = 0;      // a bit a sheet, as the table has them (from the game's thread)
static UINT64 vtImage = 0, vtFrame = 0, vtSprite = 0, vtStrip = 0, vtDirectory[3] = { 0 };

// what a scan found, per sheet: written by the fix's thread before scanDone, read by the game's after it
struct Found { BYTE* image; BYTE* frames[8]; int frameCount; BYTE* strips[4]; int stripCount; ID3D11Texture2D* texture; ID3D11ShaderResourceView* view; };
static Found found[kSheets];

static bool Holds(const char* text, const char* part) {
    if (!text) return false;
    for (int i = 0; i < 200 && text[i]; i++) {
        int k = 0;
        while (part[k] && (text[i + k] | 0x20) == (part[k] | 0x20)) k++;
        if (!part[k]) return true;
    }
    return false;
}

static bool IsImage(BYTE* object, const Sheet& sheet) {
    __try {
        const char* name = *(const char**)(object + 0x10);
        return name && strncmp(name, sheet.image, 64) == 0 && *(BYTE**)(object + 0x50) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// rows and columns as the file has them, or as the fix left them
static bool IsFrame(BYTE* object, const Sheet& sheet, bool changed) {
    __try {
        BYTE* op = object - 0x58;
        if (*(UINT64*)op != vtSprite || *(BYTE**)(op + 0x30) != object) return false;
        if (changed ? (object[0x68] != sheet.rows || object[0x69] != sheet.cols) : (object[0x68] != 8 || object[0x69] != 8)) return false;
        BYTE* reference = *(BYTE**)(op + 0x28);
        BYTE* material = reference ? *(BYTE**)(reference + 0x28) : nullptr;
        if (!material) return false;
        return Holds(*(const char**)(material + 0xd0), sheet.texture) || Holds(*(const char**)(material + 0x88), sheet.texture);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// a filmstrip operator with the grid as the file has it, or as the fix left it
static bool IsStrip(BYTE* object, const Sheet& sheet, bool changed) {
    __try {
        if (*(UINT64*)object != vtStrip) return false;
        return changed ? (object[0x74] == sheet.rows && object[0x75] == sheet.cols) : (object[0x74] == 8 && object[0x75] == 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// one of a file's objects: a material that names the sheet's texture (most are not materials: whatever lies there is read)
static bool Draws(BYTE* object, const Sheet& sheet) {
    __try {
        return Holds(*(const char**)(object + 0xd0), sheet.texture) || Holds(*(const char**)(object + 0x88), sheet.texture);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// A file's directory: its filmstrip operators, for the sheet whose texture one of its materials names.
static void Directory(BYTE* object) {
    __try {
        BYTE* list = (*(UINT32*)(object + 8) & 0xffff) ? *(BYTE**)(object + 0x28) : nullptr;     // (+8: an object's count of holders, the low half)
        if (!list) return;
        UINT32 count = *(UINT32*)(list + 0x10);
        BYTE** items = *(BYTE***)(list + 0x20);
        if (!items || count > 4096) return;
        BYTE* strips[4];
        int stripCount = 0;
        for (UINT32 i = 0; i < count; i++)
            if (items[i] && *(UINT64*)items[i] == vtStrip && stripCount < 4) strips[stripCount++] = items[i];
        if (!stripCount) return;
        for (int s = 0; s < kSheets; s++) {
            if (!sheets[s].strip || found[s].stripCount) continue;
            bool draws = false;
            for (UINT32 i = 0; i < count && !draws; i++) draws = items[i] && Draws(items[i], sheets[s]);
            for (int k = 0; draws && k < stripCount; k++)
                if (IsStrip(strips[k], sheets[s], false)) found[s].strips[found[s].stripCount++] = strips[k];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static void ScanRegion(BYTE* start, SIZE_T size) {
    __try {
        for (UINT64* at = (UINT64*)start, *end = (UINT64*)(start + (size & ~(SIZE_T)7)); at < end; at++) {
            if (*at == vtImage) {
                for (int s = 0; s < kSheets; s++)
                    if (!found[s].image && IsImage((BYTE*)at, sheets[s])) found[s].image = (BYTE*)at;
            } else if (*at == vtFrame) {
                for (int s = 0; s < kSheets; s++)
                    if (found[s].frameCount < 8 && IsFrame((BYTE*)at, sheets[s], false)) found[s].frames[found[s].frameCount++] = (BYTE*)at;
            } else if (stripUsable && (*at == vtDirectory[0] || *at == vtDirectory[1] || *at == vtDirectory[2])) {
                Directory((BYTE*)at);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {            // (a region given back while it was read: what is left of it is passed over)
    }
}

// ---- the sheets' textures, made on the render thread ----
// The scan threads read and prepare a sheet's data, but its texture and view are made in the present hook, on the thread
// that draws the game, so no D3D11 call of the fix runs beside the game's own rendering (a texture of a sheet is about
// 50 MB). Used by CausticSheet too. The scan thread waits as long as it takes: the game presents every frame, loads
// included.
struct MakeJob {
    ID3D11Device* device; const D3D11_TEXTURE2D_DESC* desc; const D3D11_SUBRESOURCE_DATA* parts;
    ID3D11Texture2D** texture; ID3D11ShaderResourceView** view; HANDLE done; bool ok;
};
static MakeJob* volatile makeJob = nullptr;
static SRWLOCK makeLock = SRWLOCK_INIT;                 // one job at a time (two scan threads)

static bool MakeOnRender(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC& d, const D3D11_SUBRESOURCE_DATA* parts,
                         ID3D11Texture2D** texture, ID3D11ShaderResourceView** view) {
    *texture = nullptr;
    *view = nullptr;
    if (!dev) return false;
    static int concurrent = -1;                         // (the driver makes resources beside the game's drawing)
    if (concurrent < 0) {
        D3D11_FEATURE_DATA_THREADING th = {};
        concurrent = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof(th))) && th.DriverConcurrentCreates ? 1 : 0;
        Log("hud sheets: the driver makes resources beside the drawing: %s", concurrent ? "yes" : "no (made in the present hook)");
    }
    if (concurrent && !(dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) {
        // (a free-threaded device whose driver makes resources concurrently: made here, on the asking thread; in the
        // present hook the upload of a whole sheet held the render thread at the first level's start, a picture or two late)
        LARGE_INTEGER t0, t1, f;
        QueryPerformanceCounter(&t0);
        bool ok = false;
        if (SUCCEEDED(dev->CreateTexture2D(&d, parts, texture))) {
            if (SUCCEEDED(dev->CreateShaderResourceView(*texture, nullptr, view))) ok = true;
            else { (*texture)->Release(); *texture = nullptr; *view = nullptr; }
        } else {
            *texture = nullptr;
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&f);
        static int told = 0;
        if (told < 8) {
            told++;
            Log("hud sheets: a %u x %u texture made off the render thread in %.1f ms%s", d.Width, d.Height,
                (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart, ok ? "" : " (FAILED)");
        }
        return ok;
    }
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done) return false;
    MakeJob job = { dev, &d, parts, texture, view, done, false };
    AcquireSRWLockExclusive(&makeLock);
    InterlockedExchangePointer((PVOID volatile*)&makeJob, &job);
    WaitForSingleObject(done, INFINITE);
    ReleaseSRWLockExclusive(&makeLock);
    CloseHandle(done);
    return job.ok;
}

static void RunMakeJob() {                              // (the present hook; a single-threaded device only)
    MakeJob* job = (MakeJob*)InterlockedExchangePointer((PVOID volatile*)&makeJob, nullptr);
    if (!job) return;
    if (SUCCEEDED(job->device->CreateTexture2D(job->desc, job->parts, job->texture))) {
        if (SUCCEEDED(job->device->CreateShaderResourceView(*job->texture, nullptr, job->view))) job->ok = true;
        else { (*job->texture)->Release(); *job->texture = nullptr; }
    }
    SetEvent(job->done);
}

// The fix's texture, made from the file: dxt5, every level the file has (each side a multiple of 4), in the original's format.
static bool Load(const Sheet& sheet, DXGI_FORMAT format, ID3D11Texture2D** texture, ID3D11ShaderResourceView** view) {
    char path[MAX_PATH];
    sprintf_s(path, "%s" SHEET_DIR "%s", folder, sheet.file);
    FILE* f = FixOpen(path, L"rb");
    if (!f) {
        Log("hud sheets: %s is not there", path);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    BYTE* data = size > 128 ? (BYTE*)malloc(size) : nullptr;
    bool read = data && fread(data, 1, size, f) == (size_t)size;
    fclose(f);
    bool done = false;
    if (read && memcmp(data, "DDS ", 4) == 0 && memcmp(data + 84, "DXT5", 4) == 0) {
        UINT height = *(UINT*)(data + 12), width = *(UINT*)(data + 16), levels = *(UINT*)(data + 28);
        if (levels == 0) levels = 1;
        D3D11_SUBRESOURCE_DATA parts[16] = {};
        size_t at = 128;
        bool whole = levels <= 16 && width <= 16384 && height <= 16384 && (width & 3) == 0 && (height & 3) == 0;
        for (UINT i = 0; whole && i < levels; i++) {
            UINT w = width >> i, h = height >> i;
            UINT bw = (w + 3) / 4, bh = (h + 3) / 4;
            if (!w || !h) { whole = false; break; }
            parts[i].pSysMem = data + at;
            parts[i].SysMemPitch = bw * 16;
            at += (size_t)bw * bh * 16;
            if (at > (size_t)size) whole = false;
        }
        if (whole) {
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = width; d.Height = height; d.MipLevels = levels; d.ArraySize = 1; d.Format = format;
            d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            done = MakeOnRender(device, d, parts, texture, view);
            Log("hud sheets: %s: %u x %u, %u levels, format %d: %s", sheet.file, width, height, levels, (int)format, done ? "made" : "NOT made");
        } else {
            Log("hud sheets: %s is not a whole dxt5 picture", path);
        }
    } else {
        Log("hud sheets: %s could not be read as a dxt5 DDS", path);
    }
    free(data);
    return done;
}

// The original texture's format, from the record the image's helper points to.
static bool Original(BYTE* image, BYTE** record, DXGI_FORMAT* format) {
    __try {
        BYTE* helper = *(BYTE**)(image + 0x50);
        BYTE* r = helper ? *(BYTE**)(helper + 0x10) : nullptr;
        ID3D11Texture2D* texture = r ? *(ID3D11Texture2D**)r : nullptr;
        if (!texture || !*(void**)(r + 0x10)) return false;
        D3D11_TEXTURE2D_DESC d;
        texture->GetDesc(&d);
        if (d.Format < DXGI_FORMAT_BC3_TYPELESS || d.Format > DXGI_FORMAT_BC3_UNORM_SRGB) return false;
        *record = r;
        *format = d.Format == DXGI_FORMAT_BC3_TYPELESS ? DXGI_FORMAT_BC3_UNORM : d.Format;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- runtime sheet generation ----
// Copies mip 0 of the game's original texture via a D3D11 staging texture on the render thread (OnPresent),
// synthesizes intermediate frames using optical flow computed in memory by flow_dis.h (premultiplied RGBA, 2x cubic warp,
// area downscale to px, per-cell mip chain, DXT5 encoding), and writes SHEET_DIR\<file> as a cache for future runs.
static volatile LONG pixelsFor = -1;                // a sheet whose original pixels the scan thread waits for
static HANDLE pixelsReady = nullptr;
static BYTE* pixelData = nullptr;                   // the original's level 0, its blocks as stored
static UINT pixelW = 0, pixelH = 0;

static void ReadPixels() {
    if (pixelsFor < 0 || !device) return;
    LONG s = InterlockedExchange(&pixelsFor, -1);
    if (s < 0) return;
    BYTE* record = nullptr;
    DXGI_FORMAT format;
    ID3D11Texture2D* original = nullptr;
    __try {
        if (found[s].image && Original(found[s].image, &record, &format)) original = *(ID3D11Texture2D**)record;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        original = nullptr;
    }
    if (original) {
        D3D11_TEXTURE2D_DESC d;
        original->GetDesc(&d);
        d.MipLevels = 1; d.ArraySize = 1; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        if (context && SUCCEEDED(device->CreateTexture2D(&d, nullptr, &staging))) {
            context->CopySubresourceRegion(staging, 0, 0, 0, 0, original, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                UINT bw = (d.Width + 3) / 4, bh = (d.Height + 3) / 4;
                BYTE* data = (BYTE*)malloc((size_t)bw * bh * 16);
                if (data) {
                    for (UINT y = 0; y < bh; y++) memcpy(data + (size_t)y * bw * 16, (BYTE*)m.pData + (size_t)y * m.RowPitch, bw * 16);
                    pixelW = d.Width; pixelH = d.Height; pixelData = data;
                }
                context->Unmap(staging, 0);
            }
            staging->Release();
        }
        if (context) context->Release();
    }
    SetEvent(pixelsReady);
}

}  // (namespace HudSheets: the maker is plain C++, outside it)
#include "hud_sheet_make.h"
namespace HudSheets {

static bool Generate(Sheet& sheet, int s, DXGI_FORMAT format, ID3D11Texture2D** texture, ID3D11ShaderResourceView** view) {
    // the original's pixels, from the render thread
    pixelData = nullptr;
    ResetEvent(pixelsReady);
    InterlockedExchange(&pixelsFor, s);
    WaitForSingleObject(pixelsReady, INFINITE);         // (no time limit: the present hook always answers, so pixelData is
    if (!pixelData) {                                   // never written after the wait has ended)
        Log("hud sheets: the original's pixels could not be read");
        return false;
    }
    ULONGLONG began = GetTickCount64();
    size_t total = 0, levelAt[16];
    UINT levels = 0, W = 0, H = 0;
    char why[160] = "";
    BYTE* dds = SheetMake::MakeSheet(pixelData, pixelW, pixelH, sheet.used, 8, sheet.cols, sheet.rows, sheet.times, sheet.px,
                                     sheet.flowUnit, &total, &levels, levelAt, &W, &H, why);
    free(pixelData);
    pixelData = nullptr;
    if (!dds) { Log("hud sheets: %s not made: %s", sheet.file, why); return false; }
    const UINT count = sheet.used * sheet.times + 1;
    D3D11_SUBRESOURCE_DATA parts[16] = {};
    for (UINT l = 0; l < levels; l++) { parts[l].pSysMem = dds + 128 + levelAt[l]; parts[l].SysMemPitch = (W >> l) / 4 * 16; }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = W; d.Height = H; d.MipLevels = levels; d.ArraySize = 1; d.Format = format;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bool done = MakeOnRender(device, d, parts, texture, view);
    char out[MAX_PATH];
    sprintf_s(out, "%s" SHEET_DIR "%s", folder, sheet.file);
    bool written = done && FixWriteWhole(out, dds, total);
    free(dds);
    Log("hud sheets: %s MADE from the game's texture in %llu ms: %u pictures, %u x %u, %u levels, %s; %s", sheet.file,
        GetTickCount64() - began, count, W, H, levels, done ? "in use" : "NOT made", written ? "kept for the next start" : "not written to disk");
    return done;
}

static DWORD WINAPI Scan(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        WaitForSingleObject(wake, INFINITE);
        memset(found, 0, sizeof(found));
        MEMORY_BASIC_INFORMATION info;
        for (BYTE* at = (BYTE*)0x10000; VirtualQuery(at, &info, sizeof(info)) == sizeof(info); at = (BYTE*)info.BaseAddress + info.RegionSize)
            if (info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && info.Protect == PAGE_READWRITE)
                ScanRegion((BYTE*)info.BaseAddress, info.RegionSize);
        static int told = 0;
        for (int s = 0; s < kSheets; s++) {             // the texture is made here too: reading the file takes a moment
            if (!((wantedSheets >> s) & 1)) continue;
            if (told < 12) {
                told++;
                Log("hud sheets: scan for %s: picture %s, %d sheet settings, %d filmstrip operators", sheets[s].file,
                    found[s].image ? "found" : "not found", found[s].frameCount, found[s].stripCount);
            }
            BYTE* record = nullptr;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            if (found[s].image && (found[s].frameCount || found[s].stripCount) && !sheets[s].newView && !sheets[s].failed && Original(found[s].image, &record, &format)) {
                if (launchDone[s]) WaitForSingleObject(launchDone[s], INFINITE);
                char path[MAX_PATH];                    // the sheet as made before, else made now (motion computed by flow_dis.h)
                sprintf_s(path, "%s" SHEET_DIR "%s", folder, sheets[s].file);
                bool ok = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES && Load(sheets[s], format, &found[s].texture, &found[s].view);
                if (!ok) ok = Generate(sheets[s], s, format, &found[s].texture, &found[s].view);
                if (!ok) sheets[s].failed = true;
            }
        }
        InterlockedExchange(&scanDone, 1);
    }
}

static void Settings(Sheet& sheet, bool changed) {
    const UINT32 made = sheet.used * sheet.times;           // the new pictures of a turn (the file has one more: a copy of the first)
    for (int i = 0; i < sheet.stripCount; i++) {
        BYTE* f = sheet.strips[i];
        __try {
            if (!IsStrip(f, sheet, !changed)) continue;     // not what it was when it was found: left alone
            if (changed) {
                memcpy(sheet.stripOld[i], f + 0x74, 12);
                UINT32 flags = *(UINT32*)(f + 0x18);
                bool rounded = (flags & 8) != 0;
                Log("hud sheets: %s operator %d as found: grid %u x %u, range %s %u .. %u, flags %x (%s%s)", sheet.file, i, f[0x74], f[0x75],
                    f[0x76] ? "on" : "off", *(UINT32*)(f + 0x78), *(UINT32*)(f + 0x7c), flags,
                    rounded ? "rounded" : "not rounded", (flags & 4) ? ", loops" : "");
                f[0x74] = (BYTE)sheet.rows;
                f[0x75] = (BYTE)sheet.cols;
                f[0x76] = 1;
                *(UINT32*)(f + 0x78) = 0;
                *(UINT32*)(f + 0x7c) = rounded ? made : made - 1;
            } else {
                memcpy(f + 0x74, sheet.stripOld[i], 12);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    for (int i = 0; i < sheet.frameCount; i++) {
        BYTE* f = sheet.frames[i];
        __try {
            if (!IsFrame(f, sheet, !changed)) continue;     // not what it was when it was found: left alone
            if (changed) {
                sheet.oldRate[i] = *(float*)(f + 0x14);
                sheet.oldGrid[i][0] = f[0x68];
                sheet.oldGrid[i][1] = f[0x69];
                sheet.oldRange[i] = f[0x118];
                sheet.oldFirst[i] = *(UINT32*)(f + 0x11c);
                sheet.oldLast[i] = *(UINT32*)(f + 0x120);
                *(float*)(f + 0x14) = sheet.oldRate[i] * (float)sheet.times;
                if (f[0x118]) {
                    *(UINT32*)(f + 0x11c) *= sheet.times;
                    *(UINT32*)(f + 0x120) = (*(UINT32*)(f + 0x120) + 1) * sheet.times - 1;
                }
                f[0x68] = (BYTE)sheet.rows;
                f[0x69] = (BYTE)sheet.cols;
            } else {
                f[0x68] = sheet.oldGrid[i][0];
                f[0x69] = sheet.oldGrid[i][1];
                f[0x118] = sheet.oldRange[i];
                *(UINT32*)(f + 0x11c) = sheet.oldFirst[i];
                *(UINT32*)(f + 0x120) = sheet.oldLast[i];
                *(float*)(f + 0x14) = sheet.oldRate[i];
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}

static void Apply(int s) {
    Sheet& sheet = sheets[s];
    if (found[s].view && !sheet.newView) {
        sheet.newTexture = found[s].texture;
        sheet.newView = found[s].view;
    }
    BYTE* record = nullptr;
    DXGI_FORMAT format;
    if (!sheet.newView || !found[s].image || !IsImage(found[s].image, sheet) || !Original(found[s].image, &record, &format)) return;
    sheet.frameCount = found[s].frameCount;
    memcpy(sheet.frames, found[s].frames, sizeof(sheet.frames));
    sheet.stripCount = found[s].stripCount;
    memcpy(sheet.strips, found[s].strips, sizeof(sheet.strips));
    sheet.newTexture->AddRef();                             // the game's own count on what its record holds (it lets go
    sheet.newView->AddRef();                                // of these when it lets go of the picture): taken before the
    __try {                                                 // record holds them
        sheet.record = record;
        sheet.oldTexture = *(void**)record;
        sheet.oldView = *(void**)(record + 0x10);
        *(void**)record = sheet.newTexture;
        *(void**)(record + 0x10) = sheet.newView;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sheet.newTexture->Release();
        sheet.newView->Release();
        return;
    }
    Settings(sheet, true);
    sheet.applied = true;
    Log("hud sheets: %s in place: %d sheets and %d filmstrip operators set to %u x %u cells, %u pictures a turn (%u x %u)",
        sheet.file, sheet.frameCount, sheet.stripCount, sheet.cols, sheet.rows, sheet.used * sheet.times, sheet.used, sheet.times);
}

static bool TakeOut(Sheet& sheet) {
    __try {
        if (sheet.record && *(void**)(sheet.record + 0x10) == sheet.newView) {
            *(void**)sheet.record = sheet.oldTexture;
            *(void**)(sheet.record + 0x10) = sheet.oldView;
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

static void Restore(Sheet& sheet) {
    Settings(sheet, false);
    if (TakeOut(sheet)) {
        sheet.newTexture->Release();
        sheet.newView->Release();
    }
    sheet.applied = false;
    Log("hud sheets: %s taken out again", sheet.file);
}

// From the present hook: the device, once.
static void OnPresent(IDXGISwapChain* sc) {
    RunMakeJob();                                           // (a scan thread waits for a sheet's texture: see MakeOnRender)
    if (pixelsFor >= 0) ReadPixels();                       // (the scan thread waits for the original's pixels)
    if (device || !usable) return;
    ID3D11Device* d = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&d)) && d) {
        device = d;                                         // (kept for the whole run)
        Log("hud sheets: the game's D3D11 device, creation flags 0x%x", d->GetCreationFlags());
    }
}

// From the game's thread, every iteration of its loop.
static void Frame(UINT wanted) {                            // (a bit a sheet)
    if (!usable || !device) return;
    wantedSheets = (LONG)wanted;
    static ULONGLONG asked = 0;
    static int attempts = 0;
    bool missing = false;
    for (int s = 0; s < kSheets; s++) {
        bool want = ((wanted >> s) & 1) != 0;
        if (!want && sheets[s].applied) Restore(sheets[s]);
        if (want && !sheets[s].applied && !sheets[s].failed) missing = true;
    }
    if (!missing) return;
    if (scanning) {
        if (InterlockedCompareExchange(&scanDone, 0, 1) != 1) return;
        scanning = false;
        for (int s = 0; s < kSheets; s++)
            if (((wanted >> s) & 1) && !sheets[s].applied && !sheets[s].failed) Apply(s);
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (now - asked >= 2000 && attempts < 120) {            // (the HUD's files come in while the first level loads)
        asked = now;
        attempts++;
        if (!wake) {                                        // the fix's reading thread, made at the first need
            wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            pixelsReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE thread = wake && pixelsReady ? CreateThread(nullptr, 0, Scan, nullptr, 0, nullptr) : nullptr;
            if (!thread) {
                usable = false;
                Log("hud sheets: no thread, not used");
                return;
            }
            CloseHandle(thread);                            // (the thread runs on; the handle is not needed)
        }
        scanning = true;
        SetEvent(wake);
    }
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base) return;
    strcpy_s(folder, g_logPath);
    char* slash = strrchr(folder, '\\');
    if (slash) *(slash + 1) = 0;
    //   Steam aae9cb: movzx ecx, byte [rdi+0x69] | movzx eax, byte [rdi+0x68] | imul ecx, eax      (the sheet's grid, read)
    //   Xbox  a88f64: movzx ecx, byte [rdi+0x69] | xorps xmm11,xmm11 | movzx eax, byte [rdi+0x68] | xorps xmm7,xmm7 |
    //                 imul ecx, eax
    static const BYTE expected[11] = { 0x0f,0xb6,0x4f,0x69, 0x0f,0xb6,0x47,0x68, 0x0f,0xaf,0xc8 };
    static const BYTE expectedXbox[18] = { 0x0f,0xb6,0x4f,0x69, 0x45,0x0f,0x57,0xdb, 0x0f,0xb6,0x47,0x68, 0x0f,0x57,0xff, 0x0f,0xaf,0xc8 };
    UINT32 at = Exe::Rva(0xaae9cb);
    if (!at || memcmp(base + at, Exe::xbox ? expectedXbox : expected, Exe::xbox ? sizeof(expectedXbox) : sizeof(expected)) != 0) {
        Log("hud sheets: guard failed, not used");
        return;
    }
    const UINT32 vt[7] = { Exe::Rva(0x17126c8), Exe::Rva(0x1649268), Exe::Rva(0x1650a40), Exe::Rva(0x165acb8),
                           Exe::Rva(0x17aa500), Exe::Rva(0x17aa680), Exe::Rva(0x17b8638) };
    for (int i = 0; i < 7; i++)
        if (!vt[i]) { Log("hud sheets: a class was not found, not used"); return; }
    vtImage = (UINT64)(base + vt[0]);
    vtFrame = (UINT64)(base + vt[1]);
    vtSprite = (UINT64)(base + vt[2]);
    vtStrip = (UINT64)(base + vt[3]);
    vtDirectory[0] = (UINT64)(base + vt[4]);
    vtDirectory[1] = (UINT64)(base + vt[5]);
    vtDirectory[2] = (UINT64)(base + vt[6]);
    //   Steam a8e25b: movzx ecx, byte [rbx+0x75] | movzx eax, byte [rbx+0x74] | imul ecx, eax      (a filmstrip operator's grid, read)
    //   Xbox  a695a1: movzx ecx, byte [rsi+0x75] | mov edx,ebx | movzx eax, byte [rsi+0x74] | imul ecx, eax
    static const BYTE expectedStrip[11] = { 0x0f,0xb6,0x4b,0x75, 0x0f,0xb6,0x43,0x74, 0x0f,0xaf,0xc8 };
    static const BYTE expectedStripXbox[13] = { 0x0f,0xb6,0x4e,0x75, 0x8b,0xd3, 0x0f,0xb6,0x46,0x74, 0x0f,0xaf,0xc8 };
    UINT32 atStrip = Exe::Rva(0xa8e25b);
    stripUsable = atStrip && memcmp(base + atStrip, Exe::xbox ? expectedStripXbox : expectedStrip,
                                    Exe::xbox ? sizeof(expectedStripXbox) : sizeof(expectedStrip)) == 0;
    usable = true;
    Log("hud sheets: ready (Wumpa fruit and crate sheets)%s", stripUsable ? "" : "; the filmstrip operators' guard failed: the crate's sheet is not used");
}

}  // namespace HudSheets
