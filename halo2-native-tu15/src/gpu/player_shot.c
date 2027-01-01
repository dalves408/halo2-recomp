/* player_shot.c - F12: the picture on the screen as a PNG in <install folder>\\Screenshots (issue #99), as the Linux
 * game's (linux-game/app_linux.c). The frame is copied on the GPU, read back a frame or more later without waiting,
 * and written by a thread of its own, so the game does not stop for it. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "player_shot.h"
#include "../settings.h"

int xbox_FramebufferKeyDown(int vk);            /* toolkit fb_present.c: only while the game's window has the keyboard */

typedef struct { uint8_t *px; uint32_t w, h; } Shot;

static ID3D11Texture2D *s_stage;
static uint32_t s_w, s_h;
static int s_was;

static int save_png(const wchar_t *path, const Shot *s)
{
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    int ok = 0;
    if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                   (void **)&factory)) &&
        SUCCEEDED(IWICImagingFactory_CreateStream(factory, &stream)) &&
        SUCCEEDED(IWICStream_InitializeFromFilename(stream, path, GENERIC_WRITE)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(factory, &GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, s->w, s->h)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt)) &&
        IsEqualGUID(&fmt, &GUID_WICPixelFormat24bppBGR) &&
        SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, s->h, s->w * 3, s->w * 3 * s->h, s->px)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) && SUCCEEDED(IWICBitmapEncoder_Commit(enc)))
        ok = 1;
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    return ok;
}

static DWORD WINAPI shot_thread(LPVOID p)
{
    Shot *s = (Shot *)p;
    char root[MAX_PATH], dir[MAX_PATH + 16], path[MAX_PATH + 64];
    wchar_t wide[MAX_PATH + 64];
    SYSTEMTIME t;
    int i, ok, com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    halo2_install_root(root, sizeof root);
    snprintf(dir, sizeof dir, "%s\\Screenshots", root);
    CreateDirectoryA(dir, NULL);
    GetLocalTime(&t);
    for (i = 0; i < 100; i++) {
        char more[8] = "";
        if (i) snprintf(more, sizeof more, "-%d", i + 1);
        snprintf(path, sizeof path, "%s\\Halo2-%04d%02d%02d-%02d%02d%02d%s.png", dir, t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute, t.wSecond, more);
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) break;
    }
    ok = MultiByteToWideChar(CP_ACP, 0, path, -1, wide, MAX_PATH + 64) && save_png(wide, s);
    if (!ok) DeleteFileA(path);
    fprintf(stderr, "[SHOT] %s %s (%ux%u)\n", ok ? "saved" : "could not save", path, s->w, s->h);
    free(s->px);
    free(s);
    if (com) CoUninitialize();
    return 0;
}

void halo2_player_shot_frame(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, uint32_t w, uint32_t h)
{
    int down = xbox_FramebufferKeyDown(VK_F12), pressed = down && !s_was;
    s_was = down;
    if (s_stage) {
        D3D11_MAPPED_SUBRESOURCE m;
        HRESULT hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)s_stage, 0, D3D11_MAP_READ,
                                             D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        Shot *s = NULL;
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        if (SUCCEEDED(hr)) {
            s = (Shot *)malloc(sizeof *s);
            if (s && (s->px = (uint8_t *)malloc((size_t)s_w * s_h * 3)) == NULL) { free(s); s = NULL; }
            if (s) {
                uint32_t x, y;
                s->w = s_w; s->h = s_h;
                for (y = 0; y < s_h; y++) {
                    const uint8_t *i = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
                    uint8_t *o = s->px + (size_t)y * s_w * 3;
                    for (x = 0; x < s_w; x++, i += 4, o += 3) { o[0] = i[0]; o[1] = i[1]; o[2] = i[2]; }
                }
            }
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)s_stage, 0);
        }
        ID3D11Texture2D_Release(s_stage);
        s_stage = NULL;
        if (s) {
            HANDLE t = CreateThread(NULL, 0, shot_thread, s, 0, NULL);
            if (t) CloseHandle(t);
            else { free(s->px); free(s); }
        }
        return;
    }
    if (pressed) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(src, &d);
        if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM && d.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS) return;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &s_stage))) { s_stage = NULL; return; }
        s_w = w < d.Width ? w : d.Width;
        s_h = h < d.Height ? h : d.Height;
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)s_stage, (ID3D11Resource *)src);
    }
}
