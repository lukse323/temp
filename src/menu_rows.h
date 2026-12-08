// ---------------- Graphics Options menu: Uncapped Physics, FPS Counter ----------------
// Adds two rows right after Max FPS in ui/GraphicsOptionsMenu.igz by hooking the screen's native igGuiList
// populator (exe+81d170) and converter (exe+80a0f0), plus one small supporting detour:
//   - exe+80bb00 (GetOptionDetails): description text for keys 102..103.
// No file I/O runs inside any GUI hook: rows mutate volatile LONGs, and SaveHudSettings (dxgi_proxy.cpp) writes from
// PresentPacing.
// Every detour, vtable slot (31 slots, +0x00..+0xf0), and helper prologue is byte-checked all-or-nothing before
// enabling; any mismatch leaves the stock menu intact.
// FPS Counter (key 102) offers Left / Right, both at the top; Uncapped Physics (key 103, Off / On) lets the physics
// follow the frame rate above 60 FPS (for the uncapped category, turning the counter red for moderators;
// g_uncappedPhysics, dxgi_proxy.cpp). The MAX FPS list itself comes from maxfps_list.txt (dxgi_proxy.cpp).
// Xbox build: the same menu and the same fields (item +0x88 / +0x90, the option's +0x60 / +0x90 / +0xa8 / +0xb0, the
// base option's +0xd0); the engine vtable slots from 0xa0 on are 0x18 further (Exe::Slot), so the option's vtable has
// 34 slots there (stepRight +0xf0, stepLeft +0xf8, refreshDisplay +0x100). The populator is 0x7f3d10. Its compiler
// inlined the two small helpers the Steam converter calls (CopyBaseOpt 81cc70, InitOpt 809e90) into its converter
// (0x7e2b3a .. 0x7e2c70): the fix does their work itself there, field for field as that inlined code does
// (CopyBaseOptOwn / InitOptOwn below); on Steam it calls the game's own.
namespace MenuRows {

static const int kKeyFpsCounter = 102;
static const int kKeyPhysics = 103;
static const int kVtableSlotsMax = 34;                  // (Steam 31: +0x00..+0xf0; Xbox 34: +0x00..+0x108)
static int kVtableSlots = 31;                           // (+0xf8 / Xbox +0x110 is the next class's vtable)

static const char* const kCornerDisplay[2] = { "Left", "Right" };

static BYTE* base = nullptr;
static bool active = false;

// Live behavior pointer (nulled immediately by CustomOnDestroy at vtable+0x38 when the menu closes)
static BYTE* g_fpsCounterBeh = nullptr;
static LONG g_displayedCorner = -1;

static void* g_customVtable[kVtableSlotsMax] = {};
static BYTE** g_initOptMeta = nullptr;                  // (Xbox: the meta InitOpt's FindBehavior reads, Steam exe+1aa3838)

// Engine function types
typedef void(__fastcall* PopulateFn)(BYTE* populator, BYTE* placeable, BYTE* itemList);
typedef void(__fastcall* ConvertFn)(BYTE* converter, BYTE* item, BYTE* placeable);
typedef void*(__fastcall* GetDetailsFn)(BYTE* menu, void* outIgStr, int key, int val);

typedef BYTE*(__fastcall* GetPoolFn)(BYTE* obj);
typedef BYTE*(__fastcall* GetPoolByIdFn)(UINT32 poolId);
typedef void(__fastcall* EnsureMetaFn)(BYTE* metaSlot, BYTE* regFn);
typedef BYTE*(__fastcall* CreateObjFn)(BYTE* meta, BYTE* pool);
typedef void*(__fastcall* StrFromCStrFn)(void* outIgStr, const char* s);
typedef void*(__fastcall* StrCopyFn)(void* outIgStr, const void* srcIgStr);
typedef void(__fastcall* StrAssignFn)(void* dstIgStr, const void* srcIgStr);
typedef void(__fastcall* StrFreeFn)(BYTE* strBlock);
typedef void(__fastcall* ListAppendFn)(BYTE* list, BYTE* item);
typedef void(__fastcall* ReleaseObjFn)(BYTE* obj);
typedef BYTE*(__fastcall* FindBehaviorFn)(BYTE* placeable, BYTE* meta, int flag);
typedef void(__fastcall* AttachBehaviorFn)(BYTE* placeable, BYTE* behavior);
typedef void(__fastcall* CopyBaseOptFn)(BYTE* behavior, BYTE* baseOpt, BYTE* placeable);
typedef void(__fastcall* InitOptFn)(BYTE* behavior, int key, void* labelIgStr, BYTE* prevPlaceable);
typedef void(__fastcall* SetOptionTextFn)(BYTE* behavior, const char* text, BYTE* textPlaceable);

static PopulateFn origPopulator = nullptr;
static ConvertFn origConverter = nullptr;
static GetDetailsFn origGetDetails = nullptr;

static GetPoolFn fnGetPool = nullptr;
static GetPoolByIdFn fnGetPoolById = nullptr;
static EnsureMetaFn fnEnsureMeta = nullptr;
static CreateObjFn fnCreateObj = nullptr;
static StrFromCStrFn fnStrFromCStr = nullptr;
static StrCopyFn fnStrCopy = nullptr;
static StrAssignFn fnStrAssign = nullptr;
static StrFreeFn fnStrFree = nullptr;
static ListAppendFn fnListAppend = nullptr;
static ReleaseObjFn fnReleaseObj = nullptr;
static FindBehaviorFn fnFindBehavior = nullptr;
static AttachBehaviorFn fnAttachBehavior = nullptr;
static CopyBaseOptFn fnCopyBaseOpt = nullptr;
static InitOptFn fnInitOpt = nullptr;
static SetOptionTextFn fnSetOptionText = nullptr;

// (the Xbox build: Steam's CopyBaseOpt exe+81cc70, as the Xbox converter's inlined copy 0x7e2b3a .. 0x7e2bd6 does it)
static void __fastcall CopyBaseOptOwn(BYTE* beh, BYTE* baseOpt, BYTE* placeable) {
    *(UINT64*)(beh + 0x98) = *(UINT64*)(baseOpt + 0x90);
    *(UINT64*)(beh + 0xa0) = *(UINT64*)(baseOpt + 0x98);
    *(UINT64*)(beh + 0xa8) = *(UINT64*)(baseOpt + 0xa0);
    *(UINT64*)(beh + 0xb0) = *(UINT64*)(baseOpt + 0xa8);
    *(UINT32*)(beh + 0xb8) = *(UINT32*)(baseOpt + 0xb0);
    *(BYTE*)(beh + 0xbc) = *(BYTE*)(baseOpt + 0xb4);
    *(BYTE*)(beh + 0xbd) = *(BYTE*)(baseOpt + 0xb5);
    *(UINT64*)(beh + 0xc0) = *(UINT64*)(baseOpt + 0xb8);
    *(UINT64*)(beh + 0xc8) = *(UINT64*)(baseOpt + 0xc0);
    *(UINT32*)(beh + 0xd8) = *(UINT32*)(baseOpt + 0xc8);
    *(UINT32*)(beh + 0xdc) = *(UINT32*)(baseOpt + 0xcc);
    *(BYTE**)(beh + 0x60) = placeable;
}

// (the Xbox build: Steam's InitOpt exe+809e90, as the Xbox converter's inlined copy 0x7e2bdf .. 0x7e2c70 does it: the
// key, the label into the text's +0x38 (+0x10 |= 0x400), the previous row's and this row's option linked both ways,
// refreshDisplay, the label copy freed)
static void __fastcall InitOptOwn(BYTE* beh, int key, void* labelIgStr, BYTE* prevPlaceable) {
    *(INT32*)(beh + 0x90) = key;
    fnStrAssign(*(BYTE**)(beh + 0xa8) + 0x38, labelIgStr);
    *(UINT32*)(*(BYTE**)(beh + 0xa8) + 0x10) |= 0x400;
    if (prevPlaceable) {
        BYTE* meta = *g_initOptMeta;
        BYTE* prev = fnFindBehavior(prevPlaceable, meta, 0);
        BYTE* self = fnFindBehavior(*(BYTE**)(beh + 0x60), meta, 0);
        if (prev && self) {
            *(BYTE**)(prev + 0xe8) = *(BYTE**)(beh + 0x60);
            *(BYTE**)(self + 0xe0) = prevPlaceable;
        }
    }
    typedef void(__fastcall* RefreshFn)(BYTE* beh);
    (*(RefreshFn*)(*(BYTE**)beh + Exe::Slot(0xe8)))(beh);
    void** label = (void**)labelIgStr;
    if (*label) fnStrFree((BYTE*)*label - 0x10);
    *label = nullptr;
}

static void __fastcall CustomRefreshDisplay(BYTE* beh) {
    if (!beh) return;
    int key = *(INT32*)(beh + 0x90);
    BYTE* textPlace = *(BYTE**)(beh + 0xb0);
    if (!textPlace) return;
    char buf[32] = {};
    if (key == kKeyFpsCounter) {
        LONG corner = InterlockedCompareExchange(&g_hudCorner, 0, 0);
        if (corner < 0 || corner > 1) corner = 0;
        g_displayedCorner = corner;
        strcpy_s(buf, kCornerDisplay[corner]);
    } else if (key == kKeyPhysics) {
        strcpy_s(buf, InterlockedCompareExchange(&g_uncappedPhysics, 0, 0) ? "On" : "Off");
    } else {
        return;
    }
    fnSetOptionText(beh, buf, textPlace);
}

static BYTE ApplyStep(BYTE* beh, int dir) {
    if (!beh) return 0;
    int key = *(INT32*)(beh + 0x90);
    if (key == kKeyFpsCounter) {                        // left arrow = Left, right arrow = Right (no wrap)
        LONG cur = InterlockedCompareExchange(&g_hudCorner, 0, 0);
        LONG next = dir > 0 ? kHudRight : 0;
        if (next == cur) return 0;
        SetHudCorner(next, "menu");
        CustomRefreshDisplay(beh);
        return 1;
    }
    if (key == kKeyPhysics) {                           // either arrow switches Off <-> On
        SetUncappedPhysics(InterlockedCompareExchange(&g_uncappedPhysics, 0, 0) ? 0 : 1, "menu");
        CustomRefreshDisplay(beh);
        return 1;
    }
    return 0;
}

static BYTE __fastcall CustomStepRight(BYTE* beh, BYTE*) {
    return ApplyStep(beh, +1);
}

static BYTE __fastcall CustomStepLeft(BYTE* beh, BYTE*) {
    return ApplyStep(beh, -1);
}

static void __fastcall CustomOnDestroy(BYTE* beh) {
    if (beh == g_fpsCounterBeh) { g_fpsCounterBeh = nullptr; g_displayedCorner = -1; }
}

static void InsertCustomListItems(BYTE* populator, BYTE* itemList) {
    if (!populator || !itemList) return;
    INT32 n0 = *(INT32*)(itemList + 0x10);
    if (n0 < 3 || n0 > 32) return;
    BYTE* itemMeta = *(BYTE**)Exe::At(base, 0x1aa3cb0);
    if (!itemMeta) return;
    BYTE* pool = fnGetPool(populator);
    if (!pool) return;

    struct RowSpec { int key; const char* label; };
    static const int kRowCount = 2;
    static const RowSpec kRows[kRowCount] = {
        { kKeyPhysics,     "Uncapped Physics" },
        { kKeyFpsCounter,  "FPS Counter" },
    };
    for (int i = 0; i < kRowCount; i++) {
        BYTE* item = fnCreateObj(itemMeta, pool);
        if (!item) return;
        *(INT32*)(item + 0x88) = kRows[i].key;
        void* tmpStr = nullptr;
        fnStrFromCStr(&tmpStr, kRows[i].label);
        fnStrAssign(item + 0x90, &tmpStr);
        if (tmpStr) fnStrFree((BYTE*)tmpStr - 0x10);
        fnListAppend(itemList, item);
        fnReleaseObj(item);
    }

    // Move the 2 newly appended entries right after GMS_MaxFPS (key 3) so indices 0 (DisplayMode)
    // and 1 (Resolution) stay untouched and all 3 FPS/HUD rows appear together near the top.
    INT32 total = *(INT32*)(itemList + 0x10);
    BYTE** arr = *(BYTE***)(itemList + 0x20);
    if (total == n0 + kRowCount && arr) {
        int fpsIdx = -1;
        for (int i = 0; i < n0; i++) {
            if (arr[i] && *(INT32*)(arr[i] + 0x88) == 3) { fpsIdx = i; break; }
        }
        if (fpsIdx >= 0 && fpsIdx + 1 < n0) {
            BYTE* added[kRowCount];
            for (int j = 0; j < kRowCount; j++) added[j] = arr[n0 + j];
            int dst = fpsIdx + 1;
            memmove(&arr[dst + kRowCount], &arr[dst], (size_t)(n0 - dst) * sizeof(BYTE*));
            for (int j = 0; j < kRowCount; j++) arr[dst + j] = added[j];
        }
    }
    static LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 5)
        Log("menu rows: inserted Uncapped Physics, FPS Counter (%d rows total)", (int)total);
}

// Called every frame on the GUI thread while GraphicsOptionsMenu is open (from HookedPopulator).
static void OnMenuFrameTick() {
    if (g_fpsCounterBeh) {
        LONG corner = InterlockedCompareExchange(&g_hudCorner, 0, 0);
        if (corner != g_displayedCorner)
            CustomRefreshDisplay(g_fpsCounterBeh);
    }
}

static void __fastcall HookedPopulator(BYTE* populator, BYTE* placeable, BYTE* itemList) {
    if (!active) { origPopulator(populator, placeable, itemList); return; }
    bool wasEmpty = itemList && *(INT32*)(itemList + 0x10) == 0;
    origPopulator(populator, placeable, itemList);
    if (wasEmpty) {
        __try { InsertCustomListItems(populator, itemList); }
        __except (EXCEPTION_EXECUTE_HANDLER) { Log("menu rows: fault in InsertCustomListItems"); }
    } else {
        __try { OnMenuFrameTick(); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

static void ConvertCustomRow(BYTE* item, BYTE* placeable, int key) {
    BYTE* baseOptMeta = *(BYTE**)Exe::At(base, 0x1aa34b0);
    if (!baseOptMeta) return;
    BYTE* baseOpt = fnFindBehavior(placeable, baseOptMeta, 0);
    if (!baseOpt || *(BYTE*)(baseOpt + 0xd0) != 0) return;

    fnEnsureMeta(Exe::At(base, 0x1aa2eb8), Exe::At(base, 0x804420));
    BYTE* maxFpsMeta = *(BYTE**)Exe::At(base, 0x1aa2eb8);
    if (!maxFpsMeta) return;
    BYTE* pool = fnGetPoolById(*(UINT32*)Exe::At(base, 0x1a08414));
    if (!pool) return;
    BYTE* beh = fnCreateObj(maxFpsMeta, pool);
    if (!beh) return;

    *(void**)beh = (void*)g_customVtable;
    fnAttachBehavior(placeable, beh);
    fnCopyBaseOpt(beh, baseOpt, placeable);

    BYTE* prevItem = *(BYTE**)(item + 0x48);
    BYTE* prevPlace = prevItem ? *(BYTE**)(prevItem + 0x20) : nullptr;
    void* labelCopy = nullptr;
    fnStrCopy(&labelCopy, item + 0x90);
    fnInitOpt(beh, key, &labelCopy, prevPlace);         // (sets _settingType, Label_Text, calls RefreshDisplay, frees labelCopy)
    *(BYTE*)(baseOpt + 0xd0) = 1;

    if (key == kKeyFpsCounter) g_fpsCounterBeh = beh;

    fnReleaseObj(beh);
}

static void __fastcall HookedConverter(BYTE* converter, BYTE* item, BYTE* placeable) {
    if (!active || !item || !placeable) {
        origConverter(converter, item, placeable);
        return;
    }
    int key = *(INT32*)(item + 0x88);
    if (key != kKeyFpsCounter && key != kKeyPhysics) {
        origConverter(converter, item, placeable);
        return;
    }
    __try { ConvertCustomRow(item, placeable, key); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("menu rows: fault in ConvertCustomRow (key %d)", key); }
}

static void* __fastcall HookedGetDetails(BYTE* menu, void* outIgStr, int key, int val) {
    if (active && outIgStr) {
        if (key == kKeyFpsCounter) {
            fnStrFromCStr(outIgStr, "Sets which top corner of the screen displays the FPS counter, left or right.");
            return outIgStr;
        }
        if (key == kKeyPhysics) {
            fnStrFromCStr(outIgStr, "On: above 60 FPS the physics follow the frame rate, as in the unmodified game, and the FPS counter turns red.");
            return outIgStr;
        }
    }
    return origGetDetails(menu, outIgStr, key, val);
}

// The bytes at a Steam RVA's place in the running build: Steam's pattern on Steam, the Xbox one (if given) on Xbox.
static bool Match(UINT32 rva, const BYTE* pat, size_t n, const BYTE* xpat = nullptr, size_t xn = 0) {
    BYTE* at = Exe::At(base, rva);
    if (!at) return false;
    if (Exe::xbox && xpat) return memcmp(at, xpat, xn) == 0;
    return memcmp(at, pat, n) == 0;
}

static void Install() {
    base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || !(Exe::steam || Exe::xbox)) return;
    char flag[MAX_PATH];
    if (!HudFilePath("menurows.on", flag, sizeof(flag)) ||
        GetFileAttributesA(flag) == INVALID_FILE_ATTRIBUTES) {
        Log("menu rows: menurows.on not present, off");
        return;
    }

    // 3 detour target prologues
    static const BYTE bPop[16]  = { 0x40,0x55,0x41,0x56,0x48,0x83,0xec,0x48,0x41,0x83,0x78,0x10,0x00,0x49,0x8b,0xe8 };
    static const BYTE bConv[15] = { 0x40,0x56,0x57,0x41,0x56,0x48,0x83,0xec,0x30,0x4d,0x8b,0xf0,0x48,0x8b,0xf2 };
    static const BYTE bDet[15]  = { 0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x44,0x89,0x44,0x24,0x18 };

    // Engine helper prologues
    static const BYTE hGetPool[6]    = { 0x8b,0x51,0x08,0x48,0x8b,0x0d };
    static const BYTE hGetPoolId[6]  = { 0x8b,0xd1,0x41,0x83,0xc8,0xff };
    static const BYTE hEnsureMeta[7] = { 0x48,0x89,0x7c,0x24,0x18,0x41,0x56 };
    static const BYTE hCreateObj[4]  = { 0x45,0x33,0xc0,0xe9 };
    static const BYTE hStrFromC[10]  = { 0x48,0x89,0x5c,0x24,0x08,0x57,0x48,0x83,0xec,0x20 };
    static const BYTE hStrCopy[9]    = { 0x40,0x53,0x48,0x83,0xec,0x20,0x48,0x8b,0xd9 };
    static const BYTE hStrAssign[10] = { 0x48,0x89,0x5c,0x24,0x08,0x57,0x48,0x83,0xec,0x20 };
    static const BYTE hStrFree[6]    = { 0x48,0x8b,0xd1,0x48,0x8b,0x0d };
    static const BYTE hListAppend[11]= { 0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57 };
    static const BYTE hRelease[5]    = { 0x48,0x85,0xc9,0x0f,0x85 };
    static const BYTE hFindBeh[10]   = { 0x48,0x89,0x6c,0x24,0x18,0x48,0x89,0x74,0x24,0x20 };
    static const BYTE hAttach[5]     = { 0x48,0x85,0xd2,0x74,0x7a };
    static const BYTE hCopyBase[14]  = { 0x48,0x8b,0x82,0x90,0x00,0x00,0x00,0x48,0x89,0x81,0x98,0x00,0x00,0x00 };
    static const BYTE hInitOpt[12]   = { 0x40,0x57,0x48,0x83,0xec,0x20,0x89,0x91,0x90,0x00,0x00,0x00 };
    static const BYTE hSetText[5]    = { 0x4d,0x85,0xc0,0x74,0x63 };

    // The Xbox build's own bytes where they differ (the rest are the same bytes)
    static const BYTE xPop[16]       = { 0x41,0x54,0x41,0x57,0x48,0x83,0xec,0x38,0x41,0x83,0x78,0x10,0x00,0x4d,0x8b,0xf8 };
    static const BYTE xConv[14]      = { 0x40,0x55,0x56,0x57,0x48,0x83,0xec,0x30,0x49,0x8b,0xe8,0x48,0x8b,0xf2 };
    static const BYTE xGetPoolId[8]  = { 0x8b,0xd1,0x41,0xb8,0xff,0xff,0xff,0xff };
    static const BYTE xEnsureMeta[7] = { 0x48,0x89,0x7c,0x24,0x20,0x41,0x56 };
    static const BYTE xStrFree[11]   = { 0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57 };
    static const BYTE xAttach[5]     = { 0x48,0x85,0xd2,0x74,0x7b };
    static const BYTE xSetText[5]    = { 0x4d,0x85,0xc0,0x74,0x61 };

    // Vtable CGuiBehaviorMaxFpsGraphicsMenuOption (Steam 31 slots: +0x00..+0xf0; Xbox 34: +0x00..+0x108)
    kVtableSlots = Exe::xbox ? 34 : 31;
    void** origVt = (void**)Exe::At(base, 0x15dc440);
    auto slot = [](UINT32 steamOffset) { return (int)(Exe::Slot(steamOffset) / 8); };
    auto fn = [](UINT32 rva) { return (void*)Exe::At(base, rva); };
    bool ok = origVt &&
              Match(0x81d170, bPop, sizeof(bPop), xPop, sizeof(xPop)) &&
              Match(0x80a0f0, bConv, sizeof(bConv), xConv, sizeof(xConv)) &&
              Match(0x80bb00, bDet, sizeof(bDet)) &&
              Match(0xdeb6d0, hGetPool, sizeof(hGetPool)) &&
              Match(0xdf0ad0, hGetPoolId, sizeof(hGetPoolId), xGetPoolId, sizeof(xGetPoolId)) &&
              Match(0xde6dd0, hEnsureMeta, sizeof(hEnsureMeta), xEnsureMeta, sizeof(xEnsureMeta)) &&
              Match(0xddc3b0, hCreateObj, sizeof(hCreateObj)) &&
              Match(0xdce380, hStrFromC, sizeof(hStrFromC)) && Match(0xdce310, hStrCopy, sizeof(hStrCopy)) &&
              Match(0xdce680, hStrAssign, sizeof(hStrAssign)) &&
              Match(0xe6bbf0, hStrFree, sizeof(hStrFree), xStrFree, sizeof(xStrFree)) &&
              Match(0xdd3ac0, hListAppend, sizeof(hListAppend)) && Match(0xdf0e10, hRelease, sizeof(hRelease)) &&
              Match(0x9ca9f0, hFindBeh, sizeof(hFindBeh)) &&
              Match(0x9aaad0, hAttach, sizeof(hAttach), xAttach, sizeof(xAttach)) &&
              (Exe::xbox || (Match(0x81cc70, hCopyBase, sizeof(hCopyBase)) && Match(0x809e90, hInitOpt, sizeof(hInitOpt)))) &&
              Match(0x15f9e0, hSetText, sizeof(hSetText), xSetText, sizeof(xSetText)) &&
              (!Exe::xbox || Exe::At(base, 0x1aa3838)) &&
              origVt[0] == fn(0x80c010) && origVt[7] == fn(0x5e7420) &&
              origVt[slot(0xb8)] == fn(0x80e250) && origVt[slot(0xd8)] == fn(0x81b910) &&
              origVt[slot(0xe0)] == fn(0x81ae50) && origVt[slot(0xe8)] == fn(0x81aa60) &&
              origVt[slot(0xf0)] == fn(0x81be60);
    if (!ok) {
        Log("menu rows: guard failed, off");
        return;
    }

    fnGetPool       = (GetPoolFn)fn(0xdeb6d0);
    fnGetPoolById   = (GetPoolByIdFn)fn(0xdf0ad0);
    fnEnsureMeta    = (EnsureMetaFn)fn(0xde6dd0);
    fnCreateObj     = (CreateObjFn)fn(0xddc3b0);
    fnStrFromCStr   = (StrFromCStrFn)fn(0xdce380);
    fnStrCopy       = (StrCopyFn)fn(0xdce310);
    fnStrAssign     = (StrAssignFn)fn(0xdce680);
    fnStrFree       = (StrFreeFn)fn(0xe6bbf0);
    fnListAppend    = (ListAppendFn)fn(0xdd3ac0);
    fnReleaseObj    = (ReleaseObjFn)fn(0xdf0e10);
    fnFindBehavior  = (FindBehaviorFn)fn(0x9ca9f0);
    fnAttachBehavior= (AttachBehaviorFn)fn(0x9aaad0);
    fnSetOptionText = (SetOptionTextFn)fn(0x15f9e0);
    if (Exe::xbox) {                                    // (inlined there: the fix's own, field for field)
        g_initOptMeta   = (BYTE**)Exe::At(base, 0x1aa3838);
        fnCopyBaseOpt   = &CopyBaseOptOwn;
        fnInitOpt       = &InitOptOwn;
    } else {
        fnCopyBaseOpt   = (CopyBaseOptFn)fn(0x81cc70);
        fnInitOpt       = (InitOptFn)fn(0x809e90);
    }

    memcpy(g_customVtable, origVt, sizeof(void*) * kVtableSlots);
    g_customVtable[7]  = (void*)&CustomOnDestroy;       // +0x38 (igObject::destroy)
    g_customVtable[slot(0xd8)] = (void*)&CustomStepRight;      // +0xd8 (stepRight; Xbox +0xf0)
    g_customVtable[slot(0xe0)] = (void*)&CustomStepLeft;       // +0xe0 (stepLeft; Xbox +0xf8)
    g_customVtable[slot(0xe8)] = (void*)&CustomRefreshDisplay; // +0xe8 (refreshDisplay; +0xf0 jumps here; Xbox +0x100)

    if (!DetourOn(Exe::At(base, 0x81d170), (void*)&HookedPopulator, (void**)&origPopulator, "menu rows: populator 81d170") ||
        !DetourOn(Exe::At(base, 0x80a0f0), (void*)&HookedConverter, (void**)&origConverter, "menu rows: converter 80a0f0") ||
        !DetourOn(Exe::At(base, 0x80bb00), (void*)&HookedGetDetails, (void**)&origGetDetails, "menu rows: details 80bb00")) {
        Log("menu rows: a hook failed, off");
        return;
    }

    active = true;
    Log("menu rows: on (Uncapped Physics, FPS Counter added to Graphics Options)");
}

}  // namespace MenuRows
