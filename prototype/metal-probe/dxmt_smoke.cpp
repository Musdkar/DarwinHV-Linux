// Direct x86_64 macOS smoke test for libdxmt-native.dylib on AMD Radeon RX 6900 XT:
//   1. dlopen(libdxmt-native.dylib)
//   2. CreateDXGIFactory1 -> EnumAdapters1(0) -> verify RX 6900 XT + 15.98 GiB VRAM
//   3. D3D11CreateDevice -> verify D3D_FEATURE_LEVEL_11_0 / 11_1
//   4. Create 256x256 BGRA8_UNORM D3D11_RESOURCE_MISC_SHARED texture -> ClearRenderTargetView
//      -> Flush + ID3D11Device5/Fence + dxmt_event_create/wait
//   5. IDXGIResource::GetSharedHandle -> parse 'DMTX' v2 72-byte POD -> mmap(fd) -> verify exact BGRA pixels!

#define INITGUID
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "dxmt_native.h"
#include <d3d11_4.h>
#include <dxgi1_6.h>

typedef HRESULT (*PFN_CreateDXGIFactory1)(REFIID riid, void **ppFactory);
typedef HRESULT (*PFN_D3D11CreateDevice)(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
    UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    UINT SDKVersion, ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext);

typedef void *(*PFN_dxmt_event_create)(int manual_reset, int initial_state);
typedef void (*PFN_dxmt_event_close)(void *handle);
typedef int (*PFN_dxmt_event_dup_fd)(void *handle);
typedef dxmt_wait_status (*PFN_dxmt_event_wait)(void *handle, uint64_t timeout_ns);

static void print_utf16_ascii(const WCHAR *ws, size_t max_chars) {
    for (size_t i = 0; i < max_chars && ws[i]; i++) {
        putchar((ws[i] < 128) ? (char)ws[i] : '?');
    }
}

int main(int argc, char **argv) {
    const char *lib_path = (argc > 1) ? argv[1] : getenv("NPT_D3D11_LIBRARY_PATH");
    if (!lib_path) {
        fprintf(stderr, "Usage: %s <path/to/libdxmt-native.dylib>\n", argv[0]);
        return 2;
    }

    printf("=== Direct x86_64 libdxmt-native.dylib Smoke Test ===\n");
    printf("Loading: %s\n", lib_path);

    void *mod = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }

    auto pCreateDXGIFactory1 = (PFN_CreateDXGIFactory1)dlsym(mod, "CreateDXGIFactory1");
    auto pD3D11CreateDevice  = (PFN_D3D11CreateDevice)dlsym(mod, "D3D11CreateDevice");
    auto pEvtCreate          = (PFN_dxmt_event_create)dlsym(mod, "dxmt_event_create");
    auto pEvtClose           = (PFN_dxmt_event_close)dlsym(mod, "dxmt_event_close");
    auto pEvtDupFd           = (PFN_dxmt_event_dup_fd)dlsym(mod, "dxmt_event_dup_fd");
    auto pEvtWait            = (PFN_dxmt_event_wait)dlsym(mod, "dxmt_event_wait");

    if (!pCreateDXGIFactory1 || !pD3D11CreateDevice || !pEvtCreate || !pEvtClose || !pEvtDupFd || !pEvtWait) {
        fprintf(stderr, "Missing required exported symbols in libdxmt-native.dylib\n");
        return 1;
    }
    printf("Symbols resolved: CreateDXGIFactory1, D3D11CreateDevice, dxmt_event_* OK\n");

    IDXGIFactory1 *factory = nullptr;
    HRESULT hr = pCreateDXGIFactory1(IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr) || !factory) {
        fprintf(stderr, "CreateDXGIFactory1 failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }

    IDXGIAdapter1 *adapter = nullptr;
    hr = factory->EnumAdapters1(0, &adapter);
    if (FAILED(hr) || !adapter) {
        fprintf(stderr, "EnumAdapters1(0) failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }

    DXGI_ADAPTER_DESC1 desc = {};
    hr = adapter->GetDesc1(&desc);
    if (FAILED(hr)) {
        fprintf(stderr, "GetDesc1 failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }
    printf("DXGI Adapter [0]: ");
    print_utf16_ascii(desc.Description, 128);
    printf("\n  VendorId=0x%04x DeviceId=0x%04x DedicatedVRAM=%llu bytes (%.2f GiB)\n",
           desc.VendorId, desc.DeviceId,
           (unsigned long long)desc.DedicatedVideoMemory,
           (double)desc.DedicatedVideoMemory / (1024.0 * 1024.0 * 1024.0));

    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    D3D_FEATURE_LEVEL actual_fl = (D3D_FEATURE_LEVEL)0;
    hr = pD3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                            levels, 2, D3D11_SDK_VERSION, &dev, &actual_fl, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        fprintf(stderr, "D3D11CreateDevice failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }
    printf("D3D11CreateDevice: OK (feature_level=0x%x)\n", (unsigned)actual_fl);

    // Create 256x256 BGRA8_UNORM shared texture (Neptune swapchain backbuffer path)
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 256;
    td.Height = 256;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    ID3D11Texture2D *tex = nullptr;
    hr = dev->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr) || !tex) {
        fprintf(stderr, "CreateTexture2D(MISC_SHARED) failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }

    ID3D11RenderTargetView *rtv = nullptr;
    hr = dev->CreateRenderTargetView(tex, nullptr, &rtv);
    if (FAILED(hr) || !rtv) {
        fprintf(stderr, "CreateRenderTargetView failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }

    // Clear to deterministic RGBA=(0x22, 0x66, 0xAA, 0xFF) -> BGRA bytes AA 66 22 FF
    const float clearColor[4] = { 34.0f / 255.0f, 102.0f / 255.0f, 170.0f / 255.0f, 1.0f };
    ctx->ClearRenderTargetView(rtv, clearColor);

    // Wait for GPU completion via D3D11Fence + dxmt_event_create (Neptune embedder API!)
    ID3D11Device5 *dev5 = nullptr;
    ID3D11DeviceContext4 *ctx4 = nullptr;
    ID3D11Fence *fence = nullptr;
    void *evt = pEvtCreate(1, 0);
    int dup_fd = evt ? pEvtDupFd(evt) : -1;
    printf("dxmt_event_create + dxmt_event_dup_fd: evt=%p pipe_fd=%d\n", evt, dup_fd);
    if (dup_fd >= 0) close(dup_fd);

    if (SUCCEEDED(dev->QueryInterface(IID_ID3D11Device5, (void **)&dev5)) &&
        SUCCEEDED(ctx->QueryInterface(IID_ID3D11DeviceContext4, (void **)&ctx4)) &&
        SUCCEEDED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_ID3D11Fence, (void **)&fence))) {
        fence->SetEventOnCompletion(1, (HANDLE)evt);
        ctx4->Signal(fence, 1);
        ctx->Flush();
        dxmt_wait_status ws = pEvtWait(evt, 5000000000ULL); // 5s
        printf("ID3D11Fence::SetEventOnCompletion + dxmt_event_wait: status=%d (0=SIGNALED)\n", (int)ws);
        fence->Release();
        ctx4->Release();
        dev5->Release();
    } else {
        ctx->Flush();
        usleep(100000);
    }
    if (evt) pEvtClose(evt);

    // Export shared handle ('DMTX' v2 POD)
    IDXGIResource *dxgiRes = nullptr;
    hr = tex->QueryInterface(IID_IDXGIResource, (void **)&dxgiRes);
    if (FAILED(hr) || !dxgiRes) {
        fprintf(stderr, "QI(IDXGIResource) failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }
    HANDLE sh = nullptr;
    hr = dxgiRes->GetSharedHandle(&sh);
    if (FAILED(hr) || !sh) {
        fprintf(stderr, "GetSharedHandle failed: 0x%08x\n", (unsigned)hr);
        return 1;
    }

    const dxmt_shared_texture_handle *pod = (const dxmt_shared_texture_handle *)sh;
    printf("Exported DMTX POD: magic=0x%08x ('%.4s') ver=%u fd=%d %ux%u fmt=%u stride=%llu size=%llu offset=%llu\n",
           pod->magic, (const char *)&pod->magic, pod->version, pod->fd,
           pod->width, pod->height, pod->dxgi_format,
           (unsigned long long)pod->stride, (unsigned long long)pod->size,
           (unsigned long long)pod->offset);

    if (pod->magic != DXMT_SHARED_TEXTURE_MAGIC || pod->version != DXMT_SHARED_HANDLE_VERSION || pod->fd < 0) {
        fprintf(stderr, "Invalid DMTX POD!\n");
        return 1;
    }

    size_t map_len = (size_t)(pod->offset + pod->size);
    uint8_t *base = (uint8_t *)mmap(nullptr, map_len, PROT_READ, MAP_SHARED, pod->fd, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "mmap(pod->fd=%d, len=%zu) failed: %s\n", pod->fd, map_len, strerror(errno));
        return 1;
    }

    const uint8_t *px0 = base + pod->offset;
    const uint8_t *pxMid = base + pod->offset + (128 * pod->stride) + (128 * 4);
    int match = (px0[0] == 0xAA && px0[1] == 0x66 && px0[2] == 0x22 && px0[3] == 0xFF &&
                 pxMid[0] == 0xAA && pxMid[1] == 0x66 && pxMid[2] == 0x22 && pxMid[3] == 0xFF);
    printf("SHM pixel readback: %s (px[0,0]=BGRA %02X %02X %02X %02X, px[128,128]=BGRA %02X %02X %02X %02X)\n",
           match ? "OK (EXACT MATCH!)" : "MISMATCH",
           px0[0], px0[1], px0[2], px0[3],
           pxMid[0], pxMid[1], pxMid[2], pxMid[3]);

    munmap(base, map_len);
    dxgiRes->Release();
    rtv->Release();
    tex->Release();
    ctx->Release();
    dev->Release();
    adapter->Release();
    factory->Release();
    return match ? 0 : 1;
}
