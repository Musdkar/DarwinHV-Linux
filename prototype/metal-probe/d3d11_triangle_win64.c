// Freestanding 64-bit Windows PE64 Direct3D 11 Triangle Witness
// Compiled on macOS with Apple CLT clang --target=x86_64-pc-windows-msvc + mkpe64.py (no MinGW/CRT needed!)
//
// Exercises the FULL VRChat graphics pipeline inside voile-wine + AMDHV + liblkd:
//   d3d11_triangle.exe -> Neptune d3d11.dll/dxgi.dll -> nptunix -> virgl_test_server
//   -> virgl_render_server -> libdxmt-native.dylib (LLVM 15 airconv DXBC->Metal AIR 3.1)
//   -> AMD Radeon RX 6900 XT -> 'DMTX' v2 SHM -> wsd Cocoa/Metal CAMetalLayer!

#include <stdint.h>
#include "shaders_dxbc.h"

typedef int32_t  HRESULT;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef int32_t  BOOL;
typedef uint16_t WORD;
typedef uint16_t WCHAR;
typedef uint64_t SIZE_T;
typedef int64_t  LRESULT;
typedef uint64_t WPARAM;
typedef int64_t  LPARAM;
typedef void    *HANDLE;
typedef void    *HWND;
typedef void    *HINSTANCE;
typedef void    *HICON;
typedef void    *HCURSOR;
typedef void    *HBRUSH;
typedef void    *HMENU;
typedef void    *HMODULE;

typedef struct { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID;
typedef struct { uint32_t LowPart; int32_t HighPart; } LUID;
typedef struct { int32_t x, y; } POINT;
typedef struct { HWND hwnd; UINT message; WPARAM wParam; LPARAM lParam; DWORD time; POINT pt; } MSG;

typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);

typedef struct {
    UINT      cbSize;
    UINT      style;
    WNDPROC   lpfnWndProc;
    int       cbClsExtra;
    int       cbWndExtra;
    HINSTANCE hInstance;
    HICON     hIcon;
    HCURSOR   hCursor;
    HBRUSH    hbrBackground;
    const char *lpszMenuName;
    const char *lpszClassName;
    HICON     hIconSm;
} WNDCLASSEXA;

typedef struct { UINT Numerator; UINT Denominator; } DXGI_RATIONAL;
typedef struct {
    UINT Width, Height;
    DXGI_RATIONAL RefreshRate;
    UINT Format;
    UINT ScanlineOrdering;
    UINT Scaling;
} DXGI_MODE_DESC;
typedef struct { UINT Count, Quality; } DXGI_SAMPLE_DESC;
typedef struct {
    DXGI_MODE_DESC   BufferDesc;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT             BufferUsage;
    UINT             BufferCount;
    HWND             OutputWindow;
    BOOL             Windowed;
    UINT             SwapEffect;
    UINT             Flags;
} DXGI_SWAP_CHAIN_DESC;

typedef struct {
    WCHAR  Description[128];
    UINT   VendorId;
    UINT   DeviceId;
    UINT   SubSysId;
    UINT   Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID   AdapterLuid;
    UINT   Flags;
} DXGI_ADAPTER_DESC1;

typedef struct {
    const char *SemanticName;
    UINT SemanticIndex;
    UINT Format;
    UINT InputSlot;
    UINT AlignedByteOffset;
    UINT InputSlotClass;
    UINT InstanceDataStepRate;
} D3D11_INPUT_ELEMENT_DESC;

typedef struct {
    UINT ByteWidth;
    UINT Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    UINT StructureByteStride;
} D3D11_BUFFER_DESC;

typedef struct {
    const void *pSysMem;
    UINT SysMemPitch;
    UINT SysMemSlicePitch;
} D3D11_SUBRESOURCE_DATA;

typedef struct {
    float TopLeftX, TopLeftY, Width, Height, MinDepth, MaxDepth;
} D3D11_VIEWPORT;

// Win32 / D3D11 / DXGI imports
__declspec(dllimport) void      ExitProcess(UINT code);
__declspec(dllimport) HANDLE    GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) BOOL      WriteFile(HANDLE hFile, const void *buf, DWORD len, DWORD *written, void *ovl);
__declspec(dllimport) HMODULE   GetModuleHandleA(const char *name);
__declspec(dllimport) uint64_t  GetTickCount64(void);
__declspec(dllimport) void      Sleep(DWORD ms);

__declspec(dllimport) uint16_t  RegisterClassExA(const WNDCLASSEXA *wc);
__declspec(dllimport) HWND      CreateWindowExA(DWORD ex, const char *cls, const char *title, DWORD style,
                                                int x, int y, int w, int h, HWND parent, HMENU menu, HINSTANCE inst, void *param);
__declspec(dllimport) BOOL      ShowWindow(HWND hwnd, int cmd);
__declspec(dllimport) BOOL      UpdateWindow(HWND hwnd);
__declspec(dllimport) BOOL      PeekMessageA(MSG *msg, HWND hwnd, UINT fmin, UINT fmax, UINT rem);
__declspec(dllimport) BOOL      TranslateMessage(const MSG *msg);
__declspec(dllimport) LRESULT   DispatchMessageA(const MSG *msg);
__declspec(dllimport) LRESULT   DefWindowProcA(HWND hwnd, UINT msg, WPARAM w, LPARAM l);
__declspec(dllimport) BOOL      DestroyWindow(HWND hwnd);

__declspec(dllimport) HRESULT   CreateDXGIFactory1(const GUID *riid, void **ppFactory);
__declspec(dllimport) HRESULT   D3D11CreateDeviceAndSwapChain(
    void *pAdapter, UINT DriverType, HMODULE Software, UINT Flags,
    const UINT *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc,
    void **ppSwapChain, void **ppDevice, UINT *pFeatureLevel, void **ppImmediateContext);

// Minimal stdout helpers (no CRT)
static void puts_raw(const char *s) {
    HANDLE h = GetStdHandle((DWORD)-11); // STD_OUTPUT_HANDLE
    DWORD n = 0, w = 0;
    while (s[n]) n++;
    WriteFile(h, s, n, &w, (void *)0);
}

static void put_hex(uint64_t v) {
    char buf[19];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        uint8_t d = (uint8_t)((v >> (60 - i * 4)) & 0xF);
        buf[2 + i] = (d < 10) ? (char)('0' + d) : (char)('a' + d - 10);
    }
    buf[18] = 0;
    puts_raw(buf);
}

static void put_u64(uint64_t v) {
    char buf[24];
    int i = 23;
    buf[i] = 0;
    if (v == 0) { buf[--i] = '0'; }
    else { while (v > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; } }
    puts_raw(buf + i);
}

static void put_utf16(const WCHAR *ws) {
    char buf[129];
    int i = 0;
    for (; i < 128 && ws[i]; i++) buf[i] = (ws[i] < 128) ? (char)ws[i] : '?';
    buf[i] = 0;
    puts_raw(buf);
}

static void zero_mem(void *p, SIZE_T n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (SIZE_T i = 0; i < n; i++) b[i] = 0;
}

static LRESULT test_wndproc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    return DefWindowProcA(hwnd, msg, w, l);
}

// COM vtable call helper: obj is pointer to pointer to vtable array of void*
#define VTBL(obj) (*(void **)(obj))
#define VFN(obj, idx, sig) ((sig)(((void **)VTBL(obj))[idx]))

static const GUID kIID_IDXGIFactory1 = { 0x770aae78, 0xf26f, 0x4dba, {0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87} };
static const GUID kIID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, {0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c} };

typedef struct { float x, y, u, v, r, g, b, a; } Vertex;

void mainCRTStartup(void) {
    puts_raw("=== Windows x86_64 D3D11 Triangle Witness (Neptune -> DXMT -> RX 6900 XT -> wsd) ===\n");

    HINSTANCE hInst = GetModuleHandleA((const char *)0);
    WNDCLASSEXA wc;
    zero_mem(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = 0x0003; // CS_HREDRAW | CS_VREDRAW
    wc.lpfnWndProc = test_wndproc;
    wc.hInstance = hInst;
    wc.lpszClassName = "AmdhvD3D11Triangle";
    RegisterClassExA(&wc);

    HWND hwnd = CreateWindowExA(
        0, "AmdhvD3D11Triangle", "VRChat x86_64 macOS - D3D11 Triangle (RX 6900 XT)",
        0x00CF0000 | 0x10000000, // WS_OVERLAPPEDWINDOW | WS_VISIBLE
        100, 100, 640, 480,
        (HWND)0, (HMENU)0, hInst, (void *)0);
    if (!hwnd) {
        puts_raw("FAIL: CreateWindowExA returned NULL\n");
        ExitProcess(1);
    }
    ShowWindow(hwnd, 5); // SW_SHOW
    UpdateWindow(hwnd);
    puts_raw("HWND created OK: "); put_hex((uint64_t)(uintptr_t)hwnd); puts_raw("\n");

    // 1. Enumerate DXGI adapter via Neptune dxgi.dll -> DXMT
    void *factory = 0;
    HRESULT hr = CreateDXGIFactory1(&kIID_IDXGIFactory1, &factory);
    if (hr < 0 || !factory) {
        puts_raw("FAIL: CreateDXGIFactory1 hr="); put_hex((uint32_t)hr); puts_raw("\n");
        ExitProcess(2);
    }
    // IDXGIFactory1::EnumAdapters1 is vtable index 12
    void *adapter = 0;
    hr = VFN(factory, 12, HRESULT(*)(void *, UINT, void **))(factory, 0, &adapter);
    if (hr >= 0 && adapter) {
        DXGI_ADAPTER_DESC1 ad;
        zero_mem(&ad, sizeof(ad));
        // IDXGIAdapter1::GetDesc1 is vtable index 10
        hr = VFN(adapter, 10, HRESULT(*)(void *, DXGI_ADAPTER_DESC1 *))(adapter, &ad);
        if (hr >= 0) {
            puts_raw("DXGI Adapter[0]: "); put_utf16(ad.Description);
            puts_raw(" | VRAM="); put_u64(ad.DedicatedVideoMemory / (1024 * 1024));
            puts_raw(" MiB | Vendor="); put_hex(ad.VendorId); puts_raw("\n");
        }
        VFN(adapter, 2, UINT(*)(void *))(adapter); // Release
    }
    VFN(factory, 2, UINT(*)(void *))(factory);

    // 2. Create D3D11 Device + SwapChain
    DXGI_SWAP_CHAIN_DESC scd;
    zero_mem(&scd, sizeof(scd));
    scd.BufferDesc.Width = 640;
    scd.BufferDesc.Height = 480;
    scd.BufferDesc.RefreshRate.Numerator = 60;
    scd.BufferDesc.RefreshRate.Denominator = 1;
    scd.BufferDesc.Format = 87; // DXGI_FORMAT_B8G8R8A8_UNORM
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = 0x20; // DXGI_USAGE_RENDER_TARGET_OUTPUT
    scd.BufferCount = 2;
    scd.OutputWindow = hwnd;
    scd.Windowed = 1;
    scd.SwapEffect = 0; // DXGI_SWAP_EFFECT_DISCARD

    const UINT levels[2] = { 0xb100, 0xb000 }; // 11_1, 11_0
    void *swapchain = 0, *dev = 0, *ctx = 0;
    UINT fl = 0;
    hr = D3D11CreateDeviceAndSwapChain(
        (void *)0, 1 /* D3D_DRIVER_TYPE_HARDWARE */, (HMODULE)0, 0,
        levels, 2, 7 /* D3D11_SDK_VERSION */,
        &scd, &swapchain, &dev, &fl, &ctx);
    if (hr < 0 || !swapchain || !dev || !ctx) {
        puts_raw("FAIL: D3D11CreateDeviceAndSwapChain hr="); put_hex((uint32_t)hr); puts_raw("\n");
        ExitProcess(3);
    }
    puts_raw("D3D11CreateDeviceAndSwapChain OK! FeatureLevel="); put_hex(fl); puts_raw("\n");

    // 3. Get BackBuffer & CreateRenderTargetView
    // IDXGISwapChain::GetBuffer is vtable index 9
    void *backbuf = 0;
    hr = VFN(swapchain, 9, HRESULT(*)(void *, UINT, const GUID *, void **))(swapchain, 0, &kIID_ID3D11Texture2D, &backbuf);
    if (hr < 0 || !backbuf) {
        puts_raw("FAIL: SwapChain::GetBuffer hr="); put_hex((uint32_t)hr); puts_raw("\n");
        ExitProcess(4);
    }
    // ID3D11Device::CreateRenderTargetView is vtable index 9
    void *rtv = 0;
    hr = VFN(dev, 9, HRESULT(*)(void *, void *, const void *, void **))(dev, backbuf, (void *)0, &rtv);
    VFN(backbuf, 2, UINT(*)(void *))(backbuf);
    if (hr < 0 || !rtv) {
        puts_raw("FAIL: CreateRenderTargetView hr="); put_hex((uint32_t)hr); puts_raw("\n");
        ExitProcess(5);
    }

    // 4. Compile real SM 5.0 DXBC Vertex & Pixel Shaders via DXMT airconv (LLVM 15 -> Metal AIR 3.1)!
    // ID3D11Device::CreateInputLayout=11, CreateVertexShader=12, CreatePixelShader=15, CreateBuffer=3
    void *vs = 0, *ps = 0, *il = 0, *vb = 0;
    hr = VFN(dev, 12, HRESULT(*)(void *, const void *, SIZE_T, void *, void **))(dev, dxbc_vs_pass, dxbc_vs_pass_len, (void *)0, &vs);
    if (hr < 0 || !vs) { puts_raw("FAIL: CreateVertexShader hr="); put_hex((uint32_t)hr); puts_raw("\n"); ExitProcess(6); }

    hr = VFN(dev, 15, HRESULT(*)(void *, const void *, SIZE_T, void *, void **))(dev, dxbc_ps_color, dxbc_ps_color_len, (void *)0, &ps);
    if (hr < 0 || !ps) { puts_raw("FAIL: CreatePixelShader hr="); put_hex((uint32_t)hr); puts_raw("\n"); ExitProcess(7); }

    D3D11_INPUT_ELEMENT_DESC ied[3] = {
        { "POSITION", 0, 16 /* R32G32_FLOAT */,       0,  0, 0, 0 },
        { "TEXCOORD", 0, 16 /* R32G32_FLOAT */,       0,  8, 0, 0 },
        { "COLOR",    0,  2 /* R32G32B32A32_FLOAT */, 0, 16, 0, 0 },
    };
    hr = VFN(dev, 11, HRESULT(*)(void *, const D3D11_INPUT_ELEMENT_DESC *, UINT, const void *, SIZE_T, void **))(
        dev, ied, 3, dxbc_vs_pass, dxbc_vs_pass_len, &il);
    if (hr < 0 || !il) { puts_raw("FAIL: CreateInputLayout hr="); put_hex((uint32_t)hr); puts_raw("\n"); ExitProcess(8); }

    static const Vertex verts[3] = {
        {  0.0f,  0.65f, 0.5f, 0.0f,  1.0f, 0.2f, 0.2f, 1.0f }, // Red top
        {  0.65f,-0.55f, 1.0f, 1.0f,  0.2f, 1.0f, 0.2f, 1.0f }, // Green bottom-right
        { -0.65f,-0.55f, 0.0f, 1.0f,  0.2f, 0.4f, 1.0f, 1.0f }, // Blue bottom-left
    };
    D3D11_BUFFER_DESC bd;
    zero_mem(&bd, sizeof(bd));
    bd.ByteWidth = sizeof(verts);
    bd.Usage = 0;     // D3D11_USAGE_DEFAULT
    bd.BindFlags = 1; // D3D11_BIND_VERTEX_BUFFER
    D3D11_SUBRESOURCE_DATA sd = { verts, 0, 0 };
    hr = VFN(dev, 3, HRESULT(*)(void *, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, void **))(dev, &bd, &sd, &vb);
    if (hr < 0 || !vb) { puts_raw("FAIL: CreateBuffer(VB) hr="); put_hex((uint32_t)hr); puts_raw("\n"); ExitProcess(9); }

    puts_raw("DXBC shaders (vs_pass + ps_color) + InputLayout + VertexBuffer created OK!\n");

    // 5. Render 30 frames & Present via Neptune -> DXMT -> RX 6900 XT -> wsd!
    // ID3D11DeviceContext vtable indices:
    //   9=PSSetShader, 11=VSSetShader, 13=Draw, 17=IASetInputLayout, 18=IASetVertexBuffers,
    //   24=IASetPrimitiveTopology, 33=OMSetRenderTargets, 44=RSSetViewports, 50=ClearRenderTargetView
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, 640.0f, 480.0f, 0.0f, 1.0f };
    UINT stride = sizeof(Vertex), offset = 0;
    uint64_t t0 = GetTickCount64();

    const int kFrames = 120;
    for (int f = 0; f < kFrames; f++) {
        MSG msg;
        while (PeekMessageA(&msg, (HWND)0, 0, 0, 1)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        float pulse = (float)(f % 20) / 40.0f;
        float clearColor[4] = { 0.06f, 0.10f + pulse, 0.22f, 1.0f };
        VFN(ctx, 33, void(*)(void *, UINT, void *const *, void *))(ctx, 1, &rtv, (void *)0);
        VFN(ctx, 44, void(*)(void *, UINT, const D3D11_VIEWPORT *))(ctx, 1, &vp);
        VFN(ctx, 50, void(*)(void *, void *, const float[4]))(ctx, rtv, clearColor);
        VFN(ctx, 17, void(*)(void *, void *))(ctx, il);
        VFN(ctx, 18, void(*)(void *, UINT, UINT, void *const *, const UINT *, const UINT *))(ctx, 0, 1, &vb, &stride, &offset);
        VFN(ctx, 24, void(*)(void *, UINT))(ctx, 4 /* D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST */);
        VFN(ctx, 11, void(*)(void *, void *, void *const *, UINT))(ctx, vs, (void *)0, 0);
        VFN(ctx,  9, void(*)(void *, void *, void *const *, UINT))(ctx, ps, (void *)0, 0);
        VFN(ctx, 13, void(*)(void *, UINT, UINT))(ctx, 3, 0);

        // IDXGISwapChain::Present is vtable index 8
        hr = VFN(swapchain, 8, HRESULT(*)(void *, UINT, UINT))(swapchain, 1, 0);
        if (hr < 0) {
            puts_raw("FAIL: SwapChain::Present hr="); put_hex((uint32_t)hr); puts_raw("\n");
            ExitProcess(10);
        }
    }
    uint64_t elapsed = GetTickCount64() - t0;
    puts_raw("D3D11_TRIANGLE_PASS frames="); put_u64(kFrames);
    puts_raw(" elapsed_ms="); put_u64(elapsed); puts_raw("\n");

    // Clean teardown
    VFN(vb, 2, UINT(*)(void *))(vb);
    VFN(il, 2, UINT(*)(void *))(il);
    VFN(ps, 2, UINT(*)(void *))(ps);
    VFN(vs, 2, UINT(*)(void *))(vs);
    VFN(rtv, 2, UINT(*)(void *))(rtv);
    VFN(ctx, 2, UINT(*)(void *))(ctx);
    VFN(dev, 2, UINT(*)(void *))(dev);
    VFN(swapchain, 2, UINT(*)(void *))(swapchain);
    DestroyWindow(hwnd);
    ExitProcess(0);
}
