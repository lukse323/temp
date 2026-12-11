// ---------------- high-framerate interpolated underwater caustic sheet ----------------
// Smooths Crash 3's underwater caustic box lights (CBoxLight, BoxLight_Caustics*), which project causticAmbient32
// (DXT1 2048x1024, 8x4 cells of 256 px, 32-frame loop). Stock lights use a 4x4 igVfxAnimatedFrame (+0xb8) at ~12.38 Hz,
// displaying 512x256 paired patches (cells 2k | 2k+1) that step 12 times per second at any framerate.
// caustic_make.h synthesizes a 16x16-patch (8192x4096) BC7 sheet at 16x frame rate from the game's texture
// (generated at launch from the .pak archive by sheet_launch.h, with GPU readback fallback; motion computed in
// memory by flow_dis.h), caching the result as SHEET_DIR\causticAmbient32_x16_<hash>.dds.
//
// Runtime integration:
//   - Light tracking: CBoxLight::update (exe+0x1ac360) invokes frame advance at exe+0x1ac409 (hooked via
//     sim_tick.h's BoxSheetAdvance) with frame [light+0xb8] and frame-position float* at light+0xc4 (rng at +0xcc);
//     UV lookup follows via 0x18d080 -> 0xaa0710 using rows (+0x68) and cols (+0x69). Caustic lights are identified
//     by cookie string at light+0x88 (zeroed in ctor 0x593b30) containing "causticambient32".
//   - Frame settings: when active, converts each shared igVfxAnimatedFrame from 4x4 to 16x16, multiplies rate
//     (+0x14) and optional range (+0x118..+0x120) by 16, and scales each light's position (+0xc4) by 16 to preserve
//     phase.
//   - Texture swap & level unload: background scan locates the igImage2 for causticAmbient32 and swaps its D3D11
//     record's texture/SRV pointers (AddRef'd). When the level unloads, sheetView's refcount drops below sheetRefs,
//     prompting release of the fix's holds on the original resources and reset to idle.
// Guarded by instruction checks at exe+0xaae9cb (igVfxAnimatedFrame grid read) and exe+0x1ac3e0 (CBoxLight update).
#include "caustic_make.h"      // (the maker: plain C++, its own namespace)
namespace CausticSheet {

static const char* kName = "causticambient32";
static const UINT kTimes = 16, kGrid = 16;          // 16 x 16 patches: 16 new pictures per game picture

struct Light { BYTE* light; const char* cookie; bool caustic, scaled; };
struct FrameRec { BYTE* frame; float oldRate; BYTE oldRows, oldCols, oldRange; UINT32 oldFirst, oldLast; };
struct ImageRec { BYTE* image; BYTE* record; ID3D11Texture2D* texture; ID3D11ShaderResourceView* view; ULONG viewRefs; bool swapped; };
enum State { kIdle, kScanning, kReady, kApplied, kUndo, kLost };

static SRWLOCK lock = SRWLOCK_INIT;                 // the hook (the draw side's threads) and Frame (the game's thread)
static State state = kIdle;
static Light lights[64];
static int lightCount = 0;
static FrameRec frames[32];
static int frameCount = 0;
static ImageRec images[4];                          // the originals, each held once by the fix from the scan on
static int imageCount = 0;
static ULONG sheetRefs = 0;                         // the replacement view's count right after the swaps
static ULONGLONG lastCaustic = 0;                   // when a caustic light was last updated
static volatile LONG wanted = 0;

static BYTE* base = nullptr;
static ID3D11Device* device = nullptr;
static char folder[MAX_PATH] = { 0 };
static bool usable = false;
static UINT64 vtImage = 0, vtFrame = 0;
static ID3D11Texture2D* sheetTexture = nullptr;     // the fix's sheet (made or loaded once, kept for the whole run)
static ID3D11ShaderResourceView* sheetView = nullptr;
static UINT64 sheetHash = 0;
static DXGI_FORMAT sheetFormat = DXGI_FORMAT_UNKNOWN;

// the scan thread
static HANDLE wake = nullptr, pixelsReady = nullptr, launchDone = nullptr;
static volatile LONG scanDone = 0;
static bool scanning = false;
static int attempts = 0;
static ULONGLONG asked = 0;
struct Found { int count; ImageRec images[4]; bool sheet; };
static Found found;
static volatile LONG pixelsWanted = 0;
static BYTE* pixelData = nullptr;

static ULONG Refs(IUnknown* o) {
    if (!o) return 0;
    o->AddRef();
    return o->Release();
}

static UINT64 Fnv(const BYTE* p, size_t n) {
    UINT64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

// ---- the hook's side (under the lock) ----

static const char* Cookie(BYTE* light) {
    __try { return *(const char**)(light + 0x88); } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static bool IsCaustic(const char* cookie) {
    __try { return cookie && HudSheets::Holds(cookie, kName); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static Light* Find(BYTE* light) {
    for (int i = 0; i < lightCount; i++)
        if (lights[i].light == light) return &lights[i];
    return nullptr;
}

static FrameRec* FindFrame(BYTE* frame) {
    for (int i = 0; i < frameCount; i++)
        if (frames[i].frame == frame) return &frames[i];
    return nullptr;
}

static void Scale(BYTE* light, float factor) {
    __try { *(float*)(light + 0xc4) *= factor; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// The frame to 16 x 16 (once; its grid tells whether it is still the game's 4 x 4). False: not one that can be taken.
static bool Convert(BYTE* frame) {
    static int told = 0;
    __try {
        if (*(UINT64*)frame != vtFrame) return false;
        if (frame[0x68] == kGrid && frame[0x69] == kGrid && FindFrame(frame)) return true;
        if (frame[0x68] != 4 || frame[0x69] != 4) {
            if (told++ < 8) Log("caustic sheet: a caustic light's frame %p is %u x %u, not 4 x 4: left alone", frame, frame[0x68], frame[0x69]);
            return false;
        }
        FrameRec* r = FindFrame(frame);
        if (!r) {
            if (frameCount >= 32) return false;
            r = &frames[frameCount++];
            r->frame = frame;
        }
        UINT16 flags = *(UINT16*)(frame + 0x10);
        r->oldRate = *(float*)(frame + 0x14);
        r->oldRows = frame[0x68];
        r->oldCols = frame[0x69];
        r->oldRange = frame[0x118];
        r->oldFirst = *(UINT32*)(frame + 0x11c);
        r->oldLast = *(UINT32*)(frame + 0x120);
        if (told++ < 8)
            Log("caustic sheet: frame %p as found: flags %x (%s%s), rate %.4f x %d, range %s %u .. %u", frame, flags,
                (flags >> 9) & 1 ? "animated" : "NOT animated", (flags >> 11) & 1 ? ", RANDOM UV OFFSET (scales with the cell)" : "",
                r->oldRate, (int)(signed char)frame[0x1a], r->oldRange ? "on" : "off", r->oldFirst, r->oldLast);
        *(float*)(frame + 0x14) = r->oldRate * (float)kTimes;
        if (frame[0x118]) {
            *(UINT32*)(frame + 0x11c) = r->oldFirst * kTimes;
            *(UINT32*)(frame + 0x120) = (r->oldLast + 1) * kTimes - 1;
        }
        frame[0x68] = (BYTE)kGrid;
        frame[0x69] = (BYTE)kGrid;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The frame's own settings back, if it still holds ours.
static void Unconvert(BYTE* frame) {
    FrameRec* r = FindFrame(frame);
    if (!r) return;
    __try {
        if (*(UINT64*)frame != vtFrame || frame[0x68] != kGrid || frame[0x69] != kGrid) return;
        frame[0x68] = r->oldRows;
        frame[0x69] = r->oldCols;
        frame[0x118] = r->oldRange;
        *(UINT32*)(frame + 0x11c) = r->oldFirst;
        *(UINT32*)(frame + 0x120) = r->oldLast;
        *(float*)(frame + 0x14) = r->oldRate;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The record of an image found by the scan, if it still holds what the scan saw (or, ours: what the swap left).
static BYTE* Record(const ImageRec& im, bool ours) {
    __try {
        BYTE* helper = *(BYTE**)(im.image + 0x50);
        BYTE* r = helper ? *(BYTE**)(helper + 0x10) : nullptr;
        if (r != im.record) return nullptr;
        void* t = ours ? (void*)sheetTexture : (void*)im.texture;
        void* v = ours ? (void*)sheetView : (void*)im.view;
        return *(void**)r == t && *(void**)(r + 0x10) == v ? r : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static bool SwapIn() {
    for (int i = 0; i < imageCount; i++)
        if (!Record(images[i], false)) { Log("caustic sheet: image %d no longer holds the texture the scan saw: scan again", i); return false; }
    for (int i = 0; i < imageCount; i++) {
        BYTE* r = images[i].record;
        sheetTexture->AddRef();                     // the record's count on what it holds, taken before it holds them; the
        sheetView->AddRef();                        // record's count on the originals is the fix's now (released at the
        __try {                                     // swap back or the unload)
            *(void**)r = sheetTexture;
            *(void**)(r + 0x10) = sheetView;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            sheetTexture->Release();
            sheetView->Release();
            continue;
        }
        images[i].swapped = true;
    }
    sheetRefs = Refs(sheetView);
    for (int i = 0; i < imageCount; i++) images[i].viewRefs = Refs(images[i].view);
    Log("caustic sheet: in place (%d image(s)): sheet view count %lu, original view count %lu", imageCount, sheetRefs, imageCount ? images[0].viewRefs : 0);
    return true;
}

static void SwapOut() {
    for (int i = 0; i < imageCount; i++) {
        if (!images[i].swapped) continue;
        images[i].swapped = false;
        BYTE* r = Record(images[i], true);
        if (!r) continue;
        __try {
            *(void**)r = images[i].texture;
            *(void**)(r + 0x10) = images[i].view;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            continue;
        }
        sheetTexture->Release();
        sheetView->Release();
    }
    Log("caustic sheet: taken out (the bit is off)");
}

// The originals: the fix's own hold (from the scan) and, while swapped, the record's.
static void LetGo() {
    for (int i = 0; i < imageCount; i++) {
        if (images[i].swapped) { images[i].texture->Release(); images[i].view->Release(); images[i].swapped = false; }
        images[i].texture->Release();
        images[i].view->Release();
    }
    imageCount = 0;
}

// From sim_tick.h's BoxSheetAdvance: every box light's sheet counter, right before it runs.
static void OnLight(BYTE* frame, BYTE* instance) {
    if (!usable || !instance || !frame) return;
    BYTE* light = instance - 0xc4;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&lock);
    Light* e = Find(light);
    const char* cookie = Cookie(light);
    if (!e) {
        if (lightCount < 64) {
            e = &lights[lightCount++];
            e->light = light;
            e->scaled = false;
            e->cookie = cookie;
            e->caustic = IsCaustic(cookie);
            static int told = 0;
            if (told++ < 40) {
                char name[64] = "(none)";
                __try { if (cookie) { int i = 0; for (; i < 63 && cookie[i]; i++) name[i] = cookie[i]; name[i] = 0; } } __except (EXCEPTION_EXECUTE_HANDLER) { strcpy_s(name, "(unreadable)"); }
                Log("caustic sheet: box light %p, frame %p, cookie \"%s\"%s", light, frame, name, e->caustic ? ": CAUSTIC" : "");
            }
        }
    } else if (cookie != e->cookie) {                // another light at an old address
        e->cookie = cookie;
        e->caustic = IsCaustic(cookie);
        e->scaled = false;
    }
    if (!e || !e->caustic) { ReleaseSRWLockExclusive(&lock); return; }
    lastCaustic = now;
    if (state == kReady && wanted) state = SwapIn() ? kApplied : kIdle;
    else if (state == kApplied && !wanted) { SwapOut(); state = kUndo; }
    if (state == kApplied) {
        if (Convert(frame) && !e->scaled) { Scale(light, (float)kTimes); e->scaled = true; }
    } else {
        Unconvert(frame);
        if (e->scaled) { Scale(light, 1.0f / kTimes); e->scaled = false; }
    }
    ReleaseSRWLockExclusive(&lock);
}

// ---- the scan thread ----

static bool Original(BYTE* image, BYTE** record, ID3D11Texture2D** texture, ID3D11ShaderResourceView** view) {
    __try {
        BYTE* helper = *(BYTE**)(image + 0x50);
        BYTE* r = helper ? *(BYTE**)(helper + 0x10) : nullptr;
        ID3D11Texture2D* t = r ? *(ID3D11Texture2D**)r : nullptr;
        ID3D11ShaderResourceView* v = r ? *(ID3D11ShaderResourceView**)(r + 0x10) : nullptr;
        if (!t || !v || t == sheetTexture) return false;
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        if (d.Format < DXGI_FORMAT_BC1_TYPELESS || d.Format > DXGI_FORMAT_BC1_UNORM_SRGB || d.Width != 2048 || d.Height != 1024) return false;
        *record = r; *texture = t; *view = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsImage(BYTE* object) {
    __try {
        const char* name = *(const char**)(object + 0x10);
        return name && HudSheets::Holds(name, kName) && *(BYTE**)(object + 0x50) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void ScanRegion(BYTE* start, SIZE_T size) {
    __try {
        for (UINT64* at = (UINT64*)start, *end = (UINT64*)(start + (size & ~(SIZE_T)7)); at < end; at++) {
            if (*at != vtImage || found.count >= 4 || !IsImage((BYTE*)at)) continue;
            ImageRec& im = found.images[found.count];
            if (!Original((BYTE*)at, &im.record, &im.texture, &im.view)) continue;
            im.image = (BYTE*)at;
            im.texture->AddRef();                   // the fix's hold, until the image is let go (LetGo)
            im.view->AddRef();
            im.swapped = false;
            found.count++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The render thread (OnPresent): the original's level 0 as stored (DXT1 blocks).
static void ReadPixels() {
    if (!device || !InterlockedExchange(&pixelsWanted, 0)) return;     // (asked: always answered with SetEvent below)
    ID3D11Texture2D* original = found.count ? found.images[0].texture : nullptr;      // (held by the fix: alive)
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
                UINT bw = d.Width / 4, bh = d.Height / 4;
                BYTE* data = (BYTE*)malloc((size_t)bw * bh * 8);
                if (data) {
                    for (UINT y = 0; y < bh; y++) memcpy(data + (size_t)y * bw * 8, (BYTE*)m.pData + (size_t)y * m.RowPitch, bw * 8);
                    pixelData = data;
                }
                context->Unmap(staging, 0);
            }
            staging->Release();
        }
        if (context) context->Release();
    }
    SetEvent(pixelsReady);
}

static bool Create(const BYTE* dds, UINT levels, const size_t* levelAt, UINT w, UINT h, DXGI_FORMAT format) {
    D3D11_SUBRESOURCE_DATA parts[16] = {};
    for (UINT l = 0; l < levels; l++) { parts[l].pSysMem = dds + 148 + levelAt[l]; parts[l].SysMemPitch = (w >> l) / 4 * 16; }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = levels; d.ArraySize = 1; d.Format = format;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* t = nullptr;
    ID3D11ShaderResourceView* v = nullptr;
    if (!HudSheets::MakeOnRender(device, d, parts, &t, &v)) return false;   // (off the render thread: see MakeOnRender)
    AcquireSRWLockExclusive(&lock);                 // (the hook and Frame read these under the lock)
    if (sheetView) sheetView->Release();            // (an earlier sheet: a record that still holds it keeps it alive)
    if (sheetTexture) sheetTexture->Release();
    sheetTexture = t;
    sheetView = v;
    sheetFormat = format;
    ReleaseSRWLockExclusive(&lock);
    return true;
}

static BYTE* ReadWhole(const char* path, long* size) {
    FILE* f = FixOpen(path, L"rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    *size = ftell(f);
    fseek(f, 0, SEEK_SET);
    BYTE* data = *size > 0 ? (BYTE*)malloc(*size) : nullptr;
    bool read = data && fread(data, 1, *size, f) == (size_t)*size;
    fclose(f);
    if (!read) { free(data); return nullptr; }
    return data;
}

// The sheet kept from an earlier start: a whole BC7 DDS (DX10 header) of 8192 x 4096 and its levels.
static bool Load(const char* path, DXGI_FORMAT format) {
    long size = 0;
    BYTE* dds = ReadWhole(path, &size);
    if (!dds) return false;
    bool done = false;
    if (size > 148 && memcmp(dds, "DDS ", 4) == 0 && memcmp(dds + 84, "DX10", 4) == 0) {
        const UINT32* h = (const UINT32*)dds;
        UINT H = h[3], W = h[4], levels = h[7] ? h[7] : 1;
        size_t levelAt[16], total = 0;
        bool whole = W == kGrid * 512 && H == kGrid * 256 && levels <= 16 && (h[32] == 98 || h[32] == 99);
        for (UINT l = 0; whole && l < levels; l++) { levelAt[l] = total; total += (size_t)((W >> l) / 4) * ((H >> l) / 4) * 16; }
        if (whole && 148 + total <= (size_t)size) done = Create(dds, levels, levelAt, W, H, format);
        Log("caustic sheet: %s: %u x %u, %u levels: %s", path, W, H, levels, done ? "loaded" : "NOT usable");
    }
    free(dds);
    return done;
}

static bool Make(const char* out, DXGI_FORMAT format) {
    ULONGLONG began = GetTickCount64();
    size_t total = 0, levelAt[16];
    UINT levels = 0, W = 0, H = 0;
    char why[160] = "";
    BYTE* dds = CausticMake::MakeSheet(pixelData, 2048, 1024, kTimes, kGrid, kGrid,
                                       format == DXGI_FORMAT_BC7_UNORM_SRGB ? 99u : 98u, &total, &levels, levelAt, &W, &H, why);
    if (!dds) { Log("caustic sheet: not made: %s", why); return false; }
    bool done = Create(dds, levels, levelAt, W, H, format);
    bool written = done && FixWriteWhole(out, dds, total);
    free(dds);
    Log("caustic sheet: MADE from the game's texture in %llu ms: %u x %u, %u levels, %s; %s", GetTickCount64() - began,
        W, H, levels, done ? "in use" : "NOT made", written ? out : "not written to disk");
    return done;
}

static DWORD WINAPI Scan(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        WaitForSingleObject(wake, INFINITE);
        memset(&found, 0, sizeof(found));
        MEMORY_BASIC_INFORMATION info;
        for (BYTE* at = (BYTE*)0x10000; VirtualQuery(at, &info, sizeof(info)) == sizeof(info); at = (BYTE*)info.BaseAddress + info.RegionSize)
            if (info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && info.Protect == PAGE_READWRITE)
                ScanRegion((BYTE*)info.BaseAddress, info.RegionSize);
        if (found.count) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd;
            found.images[0].view->GetDesc(&vd);
            DXGI_FORMAT format = vd.Format == DXGI_FORMAT_BC1_UNORM_SRGB ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
            pixelData = nullptr;                    // the original's pixels, from the render thread
            ResetEvent(pixelsReady);
            InterlockedExchange(&pixelsWanted, 1);
            WaitForSingleObject(pixelsReady, INFINITE);    // (no time limit: the present hook always answers)
            if (pixelData) {
                if (launchDone) WaitForSingleObject(launchDone, INFINITE);
                UINT64 hash = Fnv(pixelData, (size_t)512 * 256 * 8);
                char path[MAX_PATH];
                sprintf_s(path, "%s" SHEET_DIR "causticAmbient32_x16_%08x.dds", folder, (UINT32)(hash ^ (hash >> 32)));
                if (sheetView && hash == sheetHash && format == sheetFormat) found.sheet = true;
                else if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES && Load(path, format)) found.sheet = true;
                else found.sheet = Make(path, format);
                if (found.sheet) sheetHash = hash;
                Log("caustic sheet: scan: %d image(s), view format %d, original %08x: %s", found.count, (int)vd.Format,
                    (UINT32)(hash ^ (hash >> 32)), found.sheet ? "sheet ready" : "NO sheet");
            } else {
                InterlockedExchange(&pixelsWanted, 0);
                Log("caustic sheet: the original's pixels could not be read");
            }
            free(pixelData);
            pixelData = nullptr;
        } else {
            Log("caustic sheet: scan: no causticAmbient32 picture in memory");
        }
        InterlockedExchange(&scanDone, 1);
    }
}

// ---- the game's thread ----

// From the present hook: the device, once; the original's pixels when the scan asks.
static void OnPresent(IDXGISwapChain* sc) {
    if (pixelsWanted) ReadPixels();
    if (device || !usable) return;
    ID3D11Device* d = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&d)) && d) device = d;     // (kept for the whole run)
}

// Every iteration of the game's loop.
static void Frame(bool want) {
    if (!usable || !device) return;
    wanted = want ? 1 : 0;
    ULONGLONG now = GetTickCount64();
    if (scanning) {
        if (InterlockedCompareExchange(&scanDone, 0, 1) != 1) return;
        scanning = false;
        AcquireSRWLockExclusive(&lock);
        imageCount = found.count;
        memcpy(images, found.images, sizeof(images));
        for (int i = 0; i < imageCount; i++) images[i].viewRefs = Refs(images[i].view);    // (the record's, the fix's hold, any other)
        if (found.sheet && imageCount) {
            state = kReady;
        } else {
            LetGo();
            state = kIdle;
        }
        ReleaseSRWLockExclusive(&lock);
        return;
    }
    static ULONGLONG checked = 0;
    if (now - checked < 250) return;
    checked = now;
    AcquireSRWLockExclusive(&lock);
    bool recent = lastCaustic && now - lastCaustic < 3000;
    switch (state) {
    case kIdle:
        if (!recent && lightCount) { lightCount = 0; frameCount = 0; attempts = 0; }
        if (want && recent && attempts < 10 && now - asked >= 2000) {
            if (!wake) {                            // the fix's reading thread, made at the first need
                wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                pixelsReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                HANDLE thread = wake && pixelsReady ? CreateThread(nullptr, 0, Scan, nullptr, 0, nullptr) : nullptr;
                if (!thread) {
                    usable = false;
                    Log("caustic sheet: no thread, not used");
                    break;
                }
                CloseHandle(thread);                // (the thread runs on; the handle is not needed)
            }
            asked = now;
            attempts++;
            scanning = true;
            state = kScanning;
            SetEvent(wake);
        }
        break;
    case kReady:                                    // (the hook swaps at a caustic light's next update)
        if (!recent || (imageCount && Refs(images[0].view) < images[0].viewRefs)) { LetGo(); state = kIdle; }   // (the record let go)
        break;
    case kApplied:                                  // the level let go of its picture: its count on the fix's sheet is gone
        if (Refs(sheetView) < sheetRefs) {
            Log("caustic sheet: the game let go of the picture (sheet view count %lu, after the swap %lu): the originals released", Refs(sheetView), sheetRefs);
            LetGo();
            state = kLost;
        }
        break;
    case kUndo:
    case kLost: {                                   // the lights get their own settings back at their next update
        bool left = false;
        for (int i = 0; i < lightCount; i++) left |= lights[i].scaled;
        if (!left || !recent) {
            if (!recent) { lightCount = 0; frameCount = 0; }
            if (state == kUndo && imageCount && recent) state = kReady;
            else { LetGo(); state = kIdle; }
        }
        break;
    }
    default:
        break;
    }
    ReleaseSRWLockExclusive(&lock);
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
    //   1ac3e0 (Xbox 0x19ec00): lea r8, [rbx+0xc4] | mov rcx, [rbx+0xb8]      (CBoxLight's update: the position, the frame)
    static const BYTE expectedLight[14] = { 0x4c,0x8d,0x83,0xc4,0x00,0x00,0x00, 0x48,0x8b,0x8b,0xb8,0x00,0x00,0x00 };
    UINT32 atLight = Exe::Rva(0x1ac3e0);
    if (!at || !atLight ||
        memcmp(base + at, Exe::xbox ? expectedXbox : expected, Exe::xbox ? sizeof(expectedXbox) : sizeof(expected)) != 0 ||
        memcmp(base + atLight, expectedLight, sizeof(expectedLight)) != 0) {
        Log("caustic sheet: guard failed, not used");
        return;
    }
    UINT32 vi = Exe::Rva(0x17126c8), vf = Exe::Rva(0x1649268);
    if (!vi || !vf) { Log("caustic sheet: a class was not found, not used"); return; }
    vtImage = (UINT64)(base + vi);
    vtFrame = (UINT64)(base + vf);
    usable = true;
    Log("caustic sheet: ready");
}

}  // namespace CausticSheet
