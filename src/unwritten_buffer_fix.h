// ---------------- the whole picture white with bloom off (graphics preset Low): buffers nothing draws into start black ----
// Bug of the unmodified game, seen by players now and then, more on PCs with little graphics memory: from one level load to
// the next the 3D picture is white, while menus and text are right. The last step of a picture ("combinePost") adds the
// bloom (glow) buffer, half the picture's size, to the scene. With Bloom off (preset Low has it off) the bloom steps are
// left out, so nothing ever draws into that buffer, but it is still made at every level load and still added. What it holds
// then is what that piece of graphics memory held before: mostly black, so nothing is seen, but sometimes bright leftovers,
// which stay on the screen until the next level load makes another buffer.
// Fix: the engine makes a buffer when the first step that uses it, in drawing order, asks for it, and says whether that step
// reads it or draws into it. A buffer first asked for to be read has nothing in it by then: it is made with contents, all
// black. That is the bloom buffer with Bloom off, and two small ones that carry over from picture to picture (water,
// point lights) and start from leftovers too. Every other buffer is drawn into before it is read and is made as before.
// Sites: exe+0xae5e50 (Xbox 0xabe8a0) makes a step's buffer: rcx = the buffer, r8 = the step, fifth argument 0 = the step
// reads it, 1 = it draws into it; the texture itself comes from ID3D11Device::CreateTexture2D, called inside.
namespace UnwrittenBufferFix {

typedef void(__fastcall* MakeFn)(BYTE* buffer, void* rdx, BYTE* step, void* r9, BYTE writes);
typedef HRESULT(STDMETHODCALLTYPE* CreateTex2DFn)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
static MakeFn realMake = nullptr;
static CreateTex2DFn realCreateTex2D = nullptr;
static thread_local bool unwritten = false;             // this thread is making a buffer that is read before it is drawn into
static volatile LONG made = 0, refused = 0;

static void __fastcall Make(BYTE* buffer, void* rdx, BYTE* step, void* r9, BYTE writes) {
    unwritten = !writes;
    realMake(buffer, rdx, step, r9, writes);
    unwritten = false;
}

static UINT BytesPerPixel(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT: return 4;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
        default: return 0;
    }
}

static HRESULT STDMETHODCALLTYPE CreateTex2D(ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc,
                                             const D3D11_SUBRESOURCE_DATA* contents, ID3D11Texture2D** out) {
    if (!unwritten || !desc || contents || !out || !(desc->BindFlags & D3D11_BIND_RENDER_TARGET) ||
        desc->Usage != D3D11_USAGE_DEFAULT || desc->SampleDesc.Count != 1 || desc->ArraySize != 1 || desc->MipLevels != 1)
        return realCreateTex2D(device, desc, contents, out);
    const UINT pitch = desc->Width * BytesPerPixel(desc->Format);
    void* black = pitch ? calloc(desc->Height, pitch) : nullptr;
    HRESULT hr = E_FAIL;
    if (black) {
        const D3D11_SUBRESOURCE_DATA start = { black, pitch, 0 };
        hr = realCreateTex2D(device, desc, &start, out);
        free(black);
    }
    if (FAILED(hr)) {                                   // (not seen: the game's own call then)
        if (InterlockedIncrement(&refused) <= 3)
            Log("unwritten buffer: %u x %u, format %u, could not be made with contents (hr 0x%08lx): made as the game does",
                desc->Width, desc->Height, desc->Format, (unsigned long)hr);
        return realCreateTex2D(device, desc, contents, out);
    }
    if (InterlockedIncrement(&made) <= 3) Log("unwritten buffer: %u x %u made black", desc->Width, desc->Height);
    return hr;
}

// From HookSwapchain: the game's device, before it makes its first buffers.
static void OnDevice(IDXGISwapChain* sc) {
    static volatile LONG once = 0;
    ID3D11Device* device = nullptr;
    if ((!Exe::steam && !Exe::xbox) || !sc || FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&device)) || !device) return;
    if (InterlockedCompareExchange(&once, 1, 0) == 0) {
        MH_Initialize();
        void* target = (*(void***)device)[5];           // ID3D11Device::CreateTexture2D
        const MH_STATUS a = MH_CreateHook(target, (void*)&CreateTex2D, (void**)&realCreateTex2D);
        const MH_STATUS b = a == MH_OK ? MH_EnableHook(target) : a;
        if (b != MH_OK) Log("unwritten buffer: the device's CreateTexture2D could not be hooked (%d, %d)", (int)a, (int)b);
    }
    device->Release();
}

static void Install() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    if (!base || (!Exe::steam && !Exe::xbox)) return;
    BYTE* make = base + (Exe::steam ? 0xae5e50 : 0xabe8a0);
    BYTE* caller = base + (Exe::steam ? 0xb01010 : 0xad9620);
    BYTE* reads = base + (Exe::steam ? 0xb0119f : 0xad976b);
    BYTE* writes = base + (Exe::steam ? 0xb011fb : 0xad97dd);
    static const BYTE start[] = { 0x48,0x8b,0xc4, 0x41,0x55, 0x48,0x81,0xec };         // mov rax,rsp | push r13 | sub rsp,..
    static const BYTE has[] = { 0x80,0x79,0x5e,0x00, 0x4c,0x8b,0xe9 };                 // cmp byte [rcx+5e],0 | mov r13,rcx
    static const BYTE pass[] = { 0x48,0x8b,0xca, 0xe9 };                               // the only caller: mov rcx,rdx | jmp make
    static const BYTE asRead[] = { 0xc6,0x44,0x24,0x20,0x00, 0xff,0x10 };              // mov byte [rsp+20],0 | call [rax]
    static const BYTE asWrite[] = { 0xc6,0x44,0x24,0x20,0x01, 0xff,0x10 };             // mov byte [rsp+20],1 | call [rax]
    if (memcmp(make, start, sizeof(start)) != 0 || memcmp(make + 12, has, sizeof(has)) != 0 ||
        memcmp(caller, pass, sizeof(pass)) != 0 || caller + 8 + *(const INT32*)(caller + 4) != make ||
        memcmp(reads, asRead, sizeof(asRead)) != 0 || memcmp(writes, asWrite, sizeof(asWrite)) != 0) {
        Log("unwritten buffer: guard failed, nothing installed");
        return;
    }
    MH_Initialize();
    const MH_STATUS a = MH_CreateHook(make, (void*)&Make, (void**)&realMake);
    const MH_STATUS b = a == MH_OK ? MH_EnableHook(make) : a;
    Log(b == MH_OK ? "unwritten buffer: installed (buffers nothing draws into start black: no white picture with Bloom off)"
                   : "unwritten buffer: hook failed (%d, %d)", (int)a, (int)b);
}

}  // namespace UnwrittenBufferFix
