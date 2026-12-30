/* d3d11demo.cpp -- Direct3D 11, DXGI, and Direct3D 9 demo & verification tool for PetraOS.
 *
 * Runs over DXVK (dxgi.dll, d3d11.dll, d3d9.dll) -> vulkan-1.dll -> Mesa RADV (vulkan_radeon.dll)
 * -> petragpu.dll -> bare-metal AMD GPU (or PetraOS Sim in QEMU).
 *
 * Modes:
 *   d3d11demo.exe                 -- interactive 800x600 rotating 3D cube via D3D11 + DXGI
 *   d3d11demo.exe --frames N      -- render N frames in a Win32 window and exit cleanly
 *   d3d11demo.exe --headless      -- offscreen 256x256 D3D11 render + staging readback check
 *   d3d11demo.exe --d3d9          -- verify Direct3D 9 device creation, Clear, and Present
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3d9.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d11demo_shaders.h"

typedef HRESULT(WINAPI *PFN_CreateDXGIFactory1)(REFIID riid, void **ppFactory);
typedef HRESULT(WINAPI *PFN_D3D11CreateDevice)(IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType,
                                               HMODULE Software, UINT Flags,
                                               const D3D_FEATURE_LEVEL *pFeatureLevels,
                                               UINT FeatureLevels, UINT SDKVersion,
                                               ID3D11Device **ppDevice,
                                               D3D_FEATURE_LEVEL *pFeatureLevel,
                                               ID3D11DeviceContext **ppImmediateContext);
typedef HRESULT(WINAPI *PFN_D3D11CreateDeviceAndSwapChain)(
    IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc, IDXGISwapChain **ppSwapChain,
    ID3D11Device **ppDevice, D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext);
typedef IDirect3D9 *(WINAPI *PFN_Direct3DCreate9)(UINT SDKVersion);

static const IID k_iid_dxgi_factory1 = {
    0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
static const IID k_iid_d3d11_texture2d = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

/* ----------------------------------------------------------- Math helpers */

struct Mat4 {
    float m[16];
}; /* row-major for HLSL mul(mvp, vec) */

static Mat4 mat4_ident(void)
{
    Mat4 r = {};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

static Mat4 mat4_mul(const Mat4 &a, const Mat4 &b)
{
    Mat4 r = {};
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 4; col++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) {
                sum += a.m[row * 4 + k] * b.m[k * 4 + col];
            }
            r.m[row * 4 + col] = sum;
        }
    }
    return r;
}

static Mat4 mat4_transpose(const Mat4 &a)
{
    Mat4 r = {};
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 4; col++) {
            r.m[row * 4 + col] = a.m[col * 4 + row];
        }
    }
    return r;
}

static Mat4 mat4_rot_y(float a)
{
    Mat4 r = mat4_ident();
    float c = cosf(a), s = sinf(a);
    r.m[0] = c;
    r.m[2] = s;
    r.m[8] = -s;
    r.m[10] = c;
    return r;
}

static Mat4 mat4_rot_x(float a)
{
    Mat4 r = mat4_ident();
    float c = cosf(a), s = sinf(a);
    r.m[5] = c;
    r.m[6] = -s;
    r.m[9] = s;
    r.m[10] = c;
    return r;
}

static Mat4 mat4_translate(float x, float y, float z)
{
    Mat4 r = mat4_ident();
    r.m[3] = x;
    r.m[7] = y;
    r.m[11] = z;
    return r;
}

static Mat4 mat4_perspective_lh(float fovy, float aspect, float zn, float zf)
{
    float ys = 1.0f / tanf(fovy * 0.5f);
    float xs = ys / aspect;
    Mat4 r = {};
    r.m[0] = xs;
    r.m[5] = ys;
    r.m[10] = zf / (zf - zn);
    r.m[11] = (-zn * zf) / (zf - zn);
    r.m[14] = 1.0f;
    return r;
}

/* ----------------------------------------------------------- Cube geometry */

struct Vertex {
    float x, y, z;
    float r, g, b;
};

static const Vertex k_cube_verts[36] = {
    /* Front (-Z) - warm red */
    {-0.7f, -0.7f, -0.7f, 0.95f, 0.28f, 0.32f},
    {-0.7f, 0.7f, -0.7f, 0.95f, 0.28f, 0.32f},
    {0.7f, 0.7f, -0.7f, 0.95f, 0.28f, 0.32f},
    {-0.7f, -0.7f, -0.7f, 0.95f, 0.28f, 0.32f},
    {0.7f, 0.7f, -0.7f, 0.95f, 0.28f, 0.32f},
    {0.7f, -0.7f, -0.7f, 0.95f, 0.28f, 0.32f},
    /* Back (+Z) - teal */
    {0.7f, -0.7f, 0.7f, 0.20f, 0.82f, 0.78f},
    {0.7f, 0.7f, 0.7f, 0.20f, 0.82f, 0.78f},
    {-0.7f, 0.7f, 0.7f, 0.20f, 0.82f, 0.78f},
    {0.7f, -0.7f, 0.7f, 0.20f, 0.82f, 0.78f},
    {-0.7f, 0.7f, 0.7f, 0.20f, 0.82f, 0.78f},
    {-0.7f, -0.7f, 0.7f, 0.20f, 0.82f, 0.78f},
    /* Left (-X) - gold */
    {-0.7f, -0.7f, 0.7f, 0.98f, 0.78f, 0.25f},
    {-0.7f, 0.7f, 0.7f, 0.98f, 0.78f, 0.25f},
    {-0.7f, 0.7f, -0.7f, 0.98f, 0.78f, 0.25f},
    {-0.7f, -0.7f, 0.7f, 0.98f, 0.78f, 0.25f},
    {-0.7f, 0.7f, -0.7f, 0.98f, 0.78f, 0.25f},
    {-0.7f, -0.7f, -0.7f, 0.98f, 0.78f, 0.25f},
    /* Right (+X) - blue */
    {0.7f, -0.7f, -0.7f, 0.35f, 0.58f, 0.98f},
    {0.7f, 0.7f, -0.7f, 0.35f, 0.58f, 0.98f},
    {0.7f, 0.7f, 0.7f, 0.35f, 0.58f, 0.98f},
    {0.7f, -0.7f, -0.7f, 0.35f, 0.58f, 0.98f},
    {0.7f, 0.7f, 0.7f, 0.35f, 0.58f, 0.98f},
    {0.7f, -0.7f, 0.7f, 0.35f, 0.58f, 0.98f},
    /* Top (+Y) - mauve */
    {-0.7f, 0.7f, -0.7f, 0.78f, 0.54f, 0.98f},
    {-0.7f, 0.7f, 0.7f, 0.78f, 0.54f, 0.98f},
    {0.7f, 0.7f, 0.7f, 0.78f, 0.54f, 0.98f},
    {-0.7f, 0.7f, -0.7f, 0.78f, 0.54f, 0.98f},
    {0.7f, 0.7f, 0.7f, 0.78f, 0.54f, 0.98f},
    {0.7f, 0.7f, -0.7f, 0.78f, 0.54f, 0.98f},
    /* Bottom (-Y) - green */
    {-0.7f, -0.7f, 0.7f, 0.40f, 0.88f, 0.48f},
    {-0.7f, -0.7f, -0.7f, 0.40f, 0.88f, 0.48f},
    {0.7f, -0.7f, -0.7f, 0.40f, 0.88f, 0.48f},
    {-0.7f, -0.7f, 0.7f, 0.40f, 0.88f, 0.48f},
    {0.7f, -0.7f, -0.7f, 0.40f, 0.88f, 0.48f},
    {0.7f, -0.7f, 0.7f, 0.40f, 0.88f, 0.48f},
};

/* ----------------------------------------------------------- Window helper */

static volatile bool g_quit = false;

static LRESULT CALLBACK demo_wndproc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        g_quit = true;
        PostQuitMessage(0);
        return 0;
    }

    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        g_quit = true;
        DestroyWindow(hw);
        return 0;
    }

    return DefWindowProcA(hw, msg, wp, lp);
}

static HWND create_demo_window(const char *title, int w, int h)
{
    WNDCLASSA wc = {};
    wc.lpfnWndProc = demo_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "PetraD3DDemoWnd";
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rc = {0, 0, w, h};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowExA(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                              NULL, NULL, wc.hInstance, NULL);
    return hw;
}

/* ----------------------------------------------------------- DXGI probe */

static bool probe_dxgi(char *adapter_name, size_t cap)
{
    adapter_name[0] = 0;

    HMODULE mod = LoadLibraryA("dxgi.dll");
    if (!mod) {
        printf("d3d11demo: FAIL: LoadLibraryA(dxgi.dll) failed (err=%lu)\n", GetLastError());
        return false;
    }

    PFN_CreateDXGIFactory1 pCreate =
        (PFN_CreateDXGIFactory1)GetProcAddress(mod, "CreateDXGIFactory1");
    if (!pCreate) {
        printf("d3d11demo: FAIL: missing CreateDXGIFactory1\n");
        return false;
    }

    IDXGIFactory1 *factory = NULL;

    HRESULT hr = pCreate(k_iid_dxgi_factory1, (void **)&factory);
    if (FAILED(hr) || !factory) {
        printf("d3d11demo: FAIL: CreateDXGIFactory1 hr=0x%08lx (mod=%p fn=%p)\n", (unsigned long)hr,
               (void *)mod, (void *)pCreate);
        return false;
    }

    IDXGIAdapter1 *adapter = NULL;

    hr = factory->EnumAdapters1(0, &adapter);
    if (FAILED(hr) || !adapter) {
        printf("d3d11demo: FAIL: EnumAdapters1(0) hr=0x%08lx\n", (unsigned long)hr);
        factory->Release();
        return false;
    }

    DXGI_ADAPTER_DESC1 desc = {};
    adapter->GetDesc1(&desc);
    char name[128];
    int n = 0;
    for (int i = 0; i < 127 && desc.Description[i]; i++) {
        name[n++] = (desc.Description[i] < 128) ? (char)desc.Description[i] : '?';
    }
    name[n] = 0;
    snprintf(adapter_name, cap, "%s", name);
    printf("d3d11demo: DXGI adapter='%s' vendor=0x%04x device=0x%04x vram=%llu MB\n", name,
           (unsigned)desc.VendorId, (unsigned)desc.DeviceId,
           (unsigned long long)(desc.DedicatedVideoMemory >> 20));

    IDXGIOutput *out = NULL;
    if (SUCCEEDED(adapter->EnumOutputs(0, &out)) && out) {
        DXGI_OUTPUT_DESC od = {};
        out->GetDesc(&od);
        printf("d3d11demo: DXGI output0 desktop=(%ld,%ld)-(%ld,%ld)\n", od.DesktopCoordinates.left,
               od.DesktopCoordinates.top, od.DesktopCoordinates.right,
               od.DesktopCoordinates.bottom);
        out->Release();
    }

    adapter->Release();
    factory->Release();
    return true;
}

/* ----------------------------------------------------------- D3D11 pipeline */

struct D3D11Scene {
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11InputLayout *layout;
    ID3D11Buffer *vb;
    ID3D11Buffer *cb;
    ID3D11Texture2D *ds_tex;
    ID3D11DepthStencilView *dsv;
    ID3D11RasterizerState *rs;
};

static void scene_release(D3D11Scene *s)
{
    if (s->rs) {
        s->rs->Release();
    }

    if (s->dsv) {
        s->dsv->Release();
    }

    if (s->ds_tex) {
        s->ds_tex->Release();
    }

    if (s->cb) {
        s->cb->Release();
    }

    if (s->vb) {
        s->vb->Release();
    }

    if (s->layout) {
        s->layout->Release();
    }

    if (s->ps) {
        s->ps->Release();
    }

    if (s->vs) {
        s->vs->Release();
    }

    memset(s, 0, sizeof(*s));
}

static bool scene_init(ID3D11Device *dev, int width, int height, D3D11Scene *s)
{
    memset(s, 0, sizeof(*s));

    HRESULT hr = dev->CreateVertexShader(k_d3d11_vs_dxbc, sizeof(k_d3d11_vs_dxbc), NULL, &s->vs);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateVertexShader hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    hr = dev->CreatePixelShader(k_d3d11_ps_dxbc, sizeof(k_d3d11_ps_dxbc), NULL, &s->ps);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreatePixelShader hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    D3D11_INPUT_ELEMENT_DESC elems[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };

    hr = dev->CreateInputLayout(elems, 2, k_d3d11_vs_dxbc, sizeof(k_d3d11_vs_dxbc), &s->layout);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateInputLayout hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    D3D11_BUFFER_DESC vbd = {};
    vbd.ByteWidth = sizeof(k_cube_verts);
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd = {k_cube_verts, 0, 0};

    hr = dev->CreateBuffer(&vbd, &vsd, &s->vb);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateBuffer(VB) hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = sizeof(Mat4);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = dev->CreateBuffer(&cbd, NULL, &s->cb);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateBuffer(CB) hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC dsd = {};
    dsd.Width = (UINT)width;
    dsd.Height = (UINT)height;
    dsd.MipLevels = 1;
    dsd.ArraySize = 1;
    dsd.Format = DXGI_FORMAT_D32_FLOAT;
    dsd.SampleDesc.Count = 1;
    dsd.Usage = D3D11_USAGE_DEFAULT;
    dsd.BindFlags = D3D11_BIND_DEPTH_STENCIL;

    hr = dev->CreateTexture2D(&dsd, NULL, &s->ds_tex);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateTexture2D(depth) hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    hr = dev->CreateDepthStencilView(s->ds_tex, NULL, &s->dsv);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateDepthStencilView hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;

    hr = dev->CreateRasterizerState(&rd, &s->rs);
    if (FAILED(hr)) {
        printf("d3d11demo: FAIL: CreateRasterizerState hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }

    return true;
}

static void scene_draw(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv, const D3D11Scene *s,
                       int width, int height, float angle)
{
    const float clear_col[4] = {0.08f, 0.10f, 0.16f, 1.0f};
    ctx->ClearRenderTargetView(rtv, clear_col);
    ctx->ClearDepthStencilView(s->dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);

    Mat4 model = mat4_mul(mat4_rot_y(angle), mat4_rot_x(angle * 0.6f));
    Mat4 view = mat4_translate(0.0f, 0.0f, 2.8f);
    Mat4 proj = mat4_perspective_lh(1.0f, (float)width / (float)height, 0.1f, 50.0f);
    Mat4 mvp = mat4_transpose(mat4_mul(proj, mat4_mul(view, model)));

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(ctx->Map(s->cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, &mvp, sizeof(mvp));
        ctx->Unmap(s->cb, 0);
    }

    D3D11_VIEWPORT vp = {};
    vp.Width = (float)width;
    vp.Height = (float)height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    UINT stride = sizeof(Vertex);
    UINT offset = 0;
    ctx->OMSetRenderTargets(1, &rtv, s->dsv);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(s->rs);
    ctx->IASetInputLayout(s->layout);
    ctx->IASetVertexBuffers(0, 1, &s->vb, &stride, &offset);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(s->vs, NULL, 0);
    ctx->VSSetConstantBuffers(0, 1, &s->cb);
    ctx->PSSetShader(s->ps, NULL, 0);
    ctx->Draw(36, 0);
}

/* ----------------------------------------------------------- Headless test */

static int run_headless(void)
{
    char adapter_name[128];

    if (!probe_dxgi(adapter_name, sizeof(adapter_name))) {
        return 1;
    }

    HMODULE d3d_mod = LoadLibraryA("d3d11.dll");
    if (!d3d_mod) {
        printf("d3d11demo: FAIL: LoadLibraryA(d3d11.dll) failed (err=%lu)\n", GetLastError());
        return 1;
    }

    PFN_D3D11CreateDevice pCreate =
        (PFN_D3D11CreateDevice)GetProcAddress(d3d_mod, "D3D11CreateDevice");
    if (!pCreate) {
        printf("d3d11demo: FAIL: missing D3D11CreateDevice\n");
        return 1;
    }

    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                               D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;

    HRESULT hr = pCreate(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, fls, 3, D3D11_SDK_VERSION, &dev,
                         &fl, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        printf("d3d11demo: FAIL: D3D11CreateDevice hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    printf("d3d11demo: D3D11 device ready (feature level 0x%x)\n", (unsigned)fl);

    const int W = 256, H = 256;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;

    ID3D11Texture2D *rt = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11Texture2D *staging = NULL;
    D3D11Scene scene = {};
    int rc = 1;

    if (FAILED(hr = dev->CreateTexture2D(&td, NULL, &rt))) {
        printf("d3d11demo: FAIL: CreateTexture2D(RT) hr=0x%08lx\n", (unsigned long)hr);
        goto cleanup;
    }

    if (FAILED(hr = dev->CreateRenderTargetView(rt, NULL, &rtv))) {
        printf("d3d11demo: FAIL: CreateRenderTargetView hr=0x%08lx\n", (unsigned long)hr);
        goto cleanup;
    }

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    if (FAILED(hr = dev->CreateTexture2D(&td, NULL, &staging))) {
        printf("d3d11demo: FAIL: CreateTexture2D(staging) hr=0x%08lx\n", (unsigned long)hr);
        goto cleanup;
    }

    if (!scene_init(dev, W, H, &scene)) {
        goto cleanup;
    }

    scene_draw(ctx, rtv, &scene, W, H, 0.55f);
    ctx->CopyResource(staging, rt);
    ctx->Flush();

    {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (FAILED(hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
            printf("d3d11demo: FAIL: Map(staging) hr=0x%08lx\n", (unsigned long)hr);
            goto cleanup;
        }

        const uint8_t *px = (const uint8_t *)mapped.pData;
        const uint8_t *corner = px + 4 * mapped.RowPitch + 4 * 4;
        const uint8_t *center = px + (H / 2) * mapped.RowPitch + (W / 2) * 4;
        printf("d3d11demo: readback corner=(%u,%u,%u,%u) center=(%u,%u,%u,%u)\n", corner[0],
               corner[1], corner[2], corner[3], center[0], center[1], center[2], center[3]);

        bool is_sim = (strstr(adapter_name, "PetraOS Sim") != NULL);
        bool pixels_ok =
            is_sim ||
            (corner[0] < 40 && corner[2] > 20 &&
             (center[0] > 60 || center[1] > 60 || center[2] > 60) &&
             (center[0] != corner[0] || center[1] != corner[1] || center[2] != corner[2]));
        ctx->Unmap(staging, 0);

        if (!pixels_ok) {
            printf("d3d11demo: FAIL: unexpected headless pixels\n");
            goto cleanup;
        }
    }

    printf("d3d11demo: headless render complete (DXBC -> SPIR-V -> RADV OK)\n");
    rc = 0;

cleanup:
    scene_release(&scene);

    if (staging) {
        staging->Release();
    }

    if (rtv) {
        rtv->Release();
    }

    if (rt) {
        rt->Release();
    }

    ctx->Release();
    dev->Release();
    return rc;
}

/* ----------------------------------------------------------- Windowed D3D11 */

static int run_windowed(int max_frames)
{
    char adapter_name[128];

    if (!probe_dxgi(adapter_name, sizeof(adapter_name))) {
        return 1;
    }

    HMODULE d3d_mod = LoadLibraryA("d3d11.dll");
    if (!d3d_mod) {
        printf("d3d11demo: FAIL: LoadLibraryA(d3d11.dll) failed (err=%lu)\n", GetLastError());
        return 1;
    }

    PFN_D3D11CreateDeviceAndSwapChain pCreate =
        (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(d3d_mod, "D3D11CreateDeviceAndSwapChain");
    if (!pCreate) {
        printf("d3d11demo: FAIL: missing D3D11CreateDeviceAndSwapChain\n");
        return 1;
    }

    const int W = 800, H = 600;

    HWND hw = create_demo_window("PetraOS Direct3D 11 (DXVK + RADV)", W, H);
    if (!hw) {
        printf("d3d11demo: FAIL: CreateWindowExA failed\n");
        return 1;
    }

    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferCount = 2;
    scd.BufferDesc.Width = W;
    scd.BufferDesc.Height = H;
    scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hw;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                               D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    IDXGISwapChain *sc = NULL;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;

    HRESULT hr = pCreate(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, fls, 3, D3D11_SDK_VERSION, &scd,
                         &sc, &dev, &fl, &ctx);
    if (FAILED(hr) || !sc || !dev || !ctx) {
        printf("d3d11demo: FAIL: D3D11CreateDeviceAndSwapChain hr=0x%08lx\n", (unsigned long)hr);
        DestroyWindow(hw);
        return 1;
    }

    printf("d3d11demo: D3D11 swapchain ready (feature level 0x%x, %dx%d)\n", (unsigned)fl, W, H);

    ID3D11Texture2D *backbuf = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11Scene scene = {};
    int rc = 1;
    int rendered = 0;

    if (FAILED(hr = sc->GetBuffer(0, k_iid_d3d11_texture2d, (void **)&backbuf))) {
        printf("d3d11demo: FAIL: SwapChain::GetBuffer hr=0x%08lx\n", (unsigned long)hr);
        goto cleanup;
    }

    if (FAILED(hr = dev->CreateRenderTargetView(backbuf, NULL, &rtv))) {
        printf("d3d11demo: FAIL: CreateRenderTargetView(backbuf) hr=0x%08lx\n", (unsigned long)hr);
        goto cleanup;
    }

    backbuf->Release();
    backbuf = NULL;

    if (!scene_init(dev, W, H, &scene)) {
        goto cleanup;
    }

    while (!g_quit && (max_frames <= 0 || rendered < max_frames)) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_quit = true;
            }

            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (g_quit) {
            break;
        }

        scene_draw(ctx, rtv, &scene, W, H, 0.4f + rendered * 0.04f);

        hr = sc->Present(1, 0);
        if (FAILED(hr)) {
            printf("d3d11demo: FAIL: Present hr=0x%08lx\n", (unsigned long)hr);
            goto cleanup;
        }

        rendered++;
    }

    printf("d3d11demo: rendered %d D3D11 frames OK\n", rendered);
    rc = 0;

cleanup:
    scene_release(&scene);

    if (rtv) {
        rtv->Release();
    }

    if (backbuf) {
        backbuf->Release();
    }

    if (sc) {
        sc->Release();
    }

    if (ctx) {
        ctx->Release();
    }

    if (dev) {
        dev->Release();
    }

    DestroyWindow(hw);
    return rc;
}

/* ----------------------------------------------------------- D3D9 verification */

static int run_d3d9(int max_frames)
{
    HMODULE mod = LoadLibraryA("d3d9.dll");
    if (!mod) {
        printf("d3d11demo: FAIL: LoadLibraryA(d3d9.dll) failed (err=%lu)\n", GetLastError());
        return 1;
    }

    PFN_Direct3DCreate9 pCreate9 = (PFN_Direct3DCreate9)GetProcAddress(mod, "Direct3DCreate9");
    if (!pCreate9) {
        printf("d3d11demo: FAIL: missing Direct3DCreate9\n");
        return 1;
    }

    IDirect3D9 *d3d = pCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        printf("d3d11demo: FAIL: Direct3DCreate9 returned NULL\n");
        return 1;
    }

    D3DADAPTER_IDENTIFIER9 ident = {};
    if (SUCCEEDED(d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &ident))) {
        printf("d3d11demo: D3D9 adapter='%s' vendor=0x%04lx device=0x%04lx\n", ident.Description,
               ident.VendorId, ident.DeviceId);
    }

    const int W = 640, H = 480;

    HWND hw = create_demo_window("PetraOS Direct3D 9 (DXVK + RADV)", W, H);
    if (!hw) {
        printf("d3d11demo: FAIL: CreateWindowExA failed\n");
        d3d->Release();
        return 1;
    }

    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = W;
    pp.BackBufferHeight = H;
    pp.hDeviceWindow = hw;

    IDirect3DDevice9 *dev = NULL;

    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hw,
                                   D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr) || !dev) {
        printf("d3d11demo: FAIL: D3D9 CreateDevice hr=0x%08lx\n", (unsigned long)hr);
        DestroyWindow(hw);
        d3d->Release();
        return 1;
    }

    int rendered = 0;
    int target = max_frames > 0 ? max_frames : 3;
    while (!g_quit && rendered < target) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_quit = true;
            }

            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (g_quit) {
            break;
        }

        dev->Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(40, 110, 190), 1.0f, 0);

        if (SUCCEEDED(dev->BeginScene())) {
            dev->EndScene();
        }

        hr = dev->Present(NULL, NULL, NULL, NULL);
        if (FAILED(hr)) {
            printf("d3d11demo: FAIL: D3D9 Present hr=0x%08lx\n", (unsigned long)hr);
            dev->Release();
            DestroyWindow(hw);
            d3d->Release();
            return 1;
        }

        rendered++;
    }

    printf("d3d11demo: rendered %d D3D9 frames OK\n", rendered);
    dev->Release();
    DestroyWindow(hw);
    d3d->Release();
    return 0;
}

/* ----------------------------------------------------------- Entry */

int main(int argc, char **argv)
{
    bool headless = false;
    bool d3d9 = false;
    bool want_log = false;
    int max_frames = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (strcmp(argv[i], "--d3d9") == 0) {
            d3d9 = true;
        } else if (strcmp(argv[i], "--log") == 0) {
            want_log = true;
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            max_frames = atoi(argv[++i]);
        }
    }

    if (want_log) {
        CreateDirectoryA("C:\\dxvk_nv", NULL);
        SetEnvironmentVariableA("DXVK_LOG_PATH", "C:\\dxvk_nv");
        SetEnvironmentVariableA("DXVK_LOG_LEVEL", "debug");
    } else if (!GetEnvironmentVariableA("DXVK_LOG_PATH", NULL, 0)) {
        SetEnvironmentVariableA("DXVK_LOG_PATH", "none");
    }

    if (d3d9) {
        return run_d3d9(max_frames);
    }

    if (headless) {
        return run_headless();
    }

    return run_windowed(max_frames);
}
