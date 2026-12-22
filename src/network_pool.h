// Raises the MP_NETWORK memory pool budget in memory from 4820 KiB to 8192 KiB to prevent exhaustion in Future Tense.
// MemoryConfiguration.igz stores the MP_NETWORK pool size as a 64-bit integer (4820) at byte offset 4156, immediately
// preceded by the five 64-bit integers { 63, 1664, 3, 1, 4 } at offsets 4116..4148. The engine allocates online-sync
// records (igNetReplicateAttribute, CEntityJipPair, igNet*Field) per replicated script variable in this pool even
// offline, and Future Tense's peak entity count can exhaust the default 4820 KiB budget.
// Hook: detours kernelbase CreateFileA/W to track handles opened for MemoryConfiguration.igz, and kernelbase ReadFile
// to patch offset 4156 in the returned buffer from 4820 to 8192 only when bytes [4116, 4164) match the expected values.
// Overlapped reads are waited on via OVERLAPPED::Internal so the caller's event state is untouched. Installed in DllMain
// because pool initialization runs before D3D/DXGI setup (while the exe image may still be encrypted).
namespace NetworkPool {

static const ULONGLONG kOffset = 4156, kOld = 4820, kNew = 8192;
static const ULONGLONG kBefore[5] = { 63, 1664, 3, 1, 4 };   // the 64-bit values at 4116 .. 4148
static const ULONGLONG kFirst = 4116, kEnd = 4164;           // the bytes checked: [4116, 4164)

typedef HANDLE(WINAPI* CreateFileWFn)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE(WINAPI* CreateFileAFn)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL(WINAPI* ReadFileFn)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static CreateFileWFn realCreateW = nullptr;
static CreateFileAFn realCreateA = nullptr;
static ReadFileFn realRead = nullptr;
static HANDLE volatile handles[8] = {};
static volatile LONG nextSlot = 0, opened = 0, patched = 0, told = 0;

static bool IsConfigName(const wchar_t* path) {
    if (!path) return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    const wchar_t* name2 = wcsrchr(path, L'/');
    if (name2 > name) name = name2;
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"MemoryConfiguration.igz") == 0;
}

static void Note(HANDLE h, const char* how) {
    if (h == INVALID_HANDLE_VALUE || !h) return;
    LONG slot = InterlockedIncrement(&nextSlot) - 1;
    handles[slot & 7] = h;
    if (InterlockedIncrement(&opened) <= 8) Log("network pool: MemoryConfiguration.igz opened (%s, handle %p)", how, h);
    FileQueueFix::Patch("MemoryConfiguration.igz opened");   // (before the level loader runs)
    HavokThreads::Patch("MemoryConfiguration.igz opened");   // (before the first map load)
}

static bool Watched(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    for (int i = 0; i < 8; i++)
        if (handles[i] == h) return true;
    return false;
}

static HANDLE WINAPI CreateW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = realCreateW(path, access, share, sa, disp, flags, tmpl);
    if (IsConfigName(path)) Note(h, "W");
    return h;
}

static HANDLE WINAPI CreateA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = realCreateA(path, access, share, sa, disp, flags, tmpl);
    if (path) {
        wchar_t wide[MAX_PATH];
        if (MultiByteToWideChar(CP_ACP, 0, path, -1, wide, MAX_PATH) && IsConfigName(wide)) Note(h, "A");
    }
    return h;
}

// The read [start, start + n) of the file in buffer: the new value put in when the checked bytes are all in it and match.
// True once the checked bytes were in a read (patched or not): the file needs no more watching.
static bool Patch(BYTE* buffer, ULONGLONG start, ULONGLONG n) {
    if (start > kFirst || start + n < kEnd) {
        if (InterlockedIncrement(&told) <= 8)
            Log("network pool: a read of MemoryConfiguration.igz (bytes %llu .. %llu) does not hold bytes %llu .. %llu: left as it is",
                start, start + n, kFirst, kEnd);
        return false;
    }
    ULONGLONG v[6];                                     // (the bytes [kFirst, kEnd): kBefore's five values, then MP_NETWORK)
    memcpy(v, buffer + (kFirst - start), sizeof(v));
    if (v[5] == kNew) {
        Log("network pool: MemoryConfiguration.igz already gives MP_NETWORK %llu KiB: left as it is", v[5]);
        return true;
    }
    if (memcmp(v, kBefore, sizeof(kBefore)) != 0 || v[5] != kOld) {
        Log("network pool: MemoryConfiguration.igz is not the known file (values at %llu: %llu %llu %llu %llu %llu, %llu): left as it is",
            kFirst, v[0], v[1], v[2], v[3], v[4], v[5]);
        return true;
    }
    memcpy(buffer + (kOffset - start), &kNew, sizeof(kNew));
    LONG k = InterlockedIncrement(&patched);
    Log("network pool: MP_NETWORK %llu KiB -> %llu KiB in the bytes the game read (read %ld, file bytes %llu .. %llu)",
        kOld, kNew, k, start, start + n);
    return true;
}

// The handle no longer watched. (Windows gives a closed handle's number to the next object opened, so a handle kept in
// the list after its file is closed would send another file's or pipe's reads through Read.)
static void Unwatch(HANDLE h) {
    for (int i = 0; i < 8; i++) InterlockedCompareExchangePointer((PVOID volatile*)&handles[i], nullptr, h);
}

static BOOL WINAPI Read(HANDLE h, LPVOID buffer, DWORD size, LPDWORD done, LPOVERLAPPED ov) {
    if (!Watched(h)) return realRead(h, buffer, size, done, ov);
    ULONGLONG start = 0;
    if (ov) start = ov->Offset | ((ULONGLONG)ov->OffsetHigh << 32);
    else {
        LARGE_INTEGER zero = {}, pos = {};
        if (SetFilePointerEx(h, zero, &pos, FILE_CURRENT)) start = (ULONGLONG)pos.QuadPart;
    }
    BOOL ok = realRead(h, buffer, size, done, ov);
    DWORD error = GetLastError();
    ULONGLONG n = 0;
    if (ok) n = done ? *done : (ov ? ov->InternalHigh : 0);
    else if (error == ERROR_IO_PENDING && ov) {
        // (an overlapped read: waited for by its status, so an auto-reset event the game waits on stays signalled)
        ULONGLONG until = GetTickCount64() + 5000;
        while (ov->Internal == STATUS_PENDING && GetTickCount64() < until) Sleep(0);
        if (ov->Internal == 0) n = ov->InternalHigh;
        else Log("network pool: an overlapped read of MemoryConfiguration.igz did not finish (status %llx): left as it is",
                 (ULONGLONG)ov->Internal);
    }
    if (n && buffer && Patch((BYTE*)buffer, start, n)) Unwatch(h);    // (decided: patched, or not the known file)
    else if (ok && n == 0) Unwatch(h);                                  // (the end of the file without the checked bytes)
    SetLastError(error);
    return ok;
}

static void Install() {
    if (realRead) return;
    char flag[MAX_PATH];
    strcpy_s(flag, g_logPath);
    char* slash = strrchr(flag, '\\');
    if (slash) *(slash + 1) = 0;
    strcat_s(flag, "networkpool.on");
    if (GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) return;
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    if (!kb) { Log("network pool: kernelbase.dll not found, nothing installed"); return; }
    void* cw = (void*)GetProcAddress(kb, "CreateFileW");
    void* ca = (void*)GetProcAddress(kb, "CreateFileA");
    void* rd = (void*)GetProcAddress(kb, "ReadFile");
    bool a = DetourOn(cw, (void*)CreateW, (void**)&realCreateW, "kernelbase CreateFileW (network pool)");
    bool b = DetourOn(ca, (void*)CreateA, (void**)&realCreateA, "kernelbase CreateFileA (network pool)");
    bool c = DetourOn(rd, (void*)Read, (void**)&realRead, "kernelbase ReadFile (network pool)");
    Log("network pool: %s (MemoryConfiguration.igz's MP_NETWORK %llu KiB given to the game as %llu KiB)",
        a && b && c ? "installed" : "NOT fully installed", kOld, kNew);
}

}  // namespace NetworkPool
