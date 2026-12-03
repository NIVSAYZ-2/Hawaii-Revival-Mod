/* HR Patch 客户端补丁 —— dinput8.dll 代理
 *
 * 目标环境：NFS13.exe = NFS13_Remove_DRM.exe（32 位，ImageBase 0x400000，代码未加密）
 *
 * 职责：
 *   1) 代理真正的 dinput8.dll（游戏只导入 DirectInput8Create）；
 *   2) 在内存里复刻 FixCrash_V2 的两处崩溃修复（字节与原版完全一致）；
 *   3) 挂钩 sub_840D00（post_photo 发包前），用 GDI+ 把游戏截取的 BGRA 编成三段
 *      JPEG，重建标准 multipart 写回游戏自己的请求体，并落盘本地 DreamShot\imageN.png。
 *
 * 设计要点：
 *   - exe 一个字节都不改；删掉本 DLL 即完全还原；
 *   - 所有补丁写入前做字节签名校验，版本不符则静默跳过；
 *   - 编码在游戏主线程完成，不需要外部助手进程；
 *   - 不写任何日志（2026-11-23 起静默），本机照片只保留无损 PNG：
 *     不再写 imageN.jpg，并在 PNG 写成功后就地删掉游戏创建的空占位。
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <stdlib.h>

#include "hr_patch_verify.h"

/* Implemented in hr_overlay.cpp (C++).  Called after the patch/version
 * checks so the overlay never starts on an unexpected executable. */
extern void hr_overlay_start(void);

/* ------------------------------------------------------------------ */
/* 目标地址、补丁字节与预检：唯一来源是 hr_patch_verify.h / .c（R22）   */
/* ------------------------------------------------------------------ */

/* PhotoRequestManager 字段偏移（本轮实测确认） */
#define PM_FULL          0x98
#define PM_W            0x90
#define PM_H            0x94
#define PM_PREVIEW       0xCC
#define PM_THUMB         0xD4
#define PM_CATEGORY      0x13Cu

#define PREVIEW_W 240
#define PREVIEW_H 135
#define THUMB_W   72
#define THUMB_H   40
#define BODY_CAP  637952

/* ------------------------------------------------------------------ */
/* GDI+ flat API（WINGDIPAPI = __stdcall）                            */
/* ------------------------------------------------------------------ */
typedef struct { UINT32 a; UINT16 b, c; BYTE d[8]; } HRP_GUID;
typedef struct {
    UINT32 GdiplusVersion;
    void  *DebugEventCallback;
    INT    SuppressBackgroundThread;
    INT    SuppressExternalCodecs;
} HRP_GDIPSTARTUP;

typedef int (__stdcall *PFN_GdiplusStartup)(ULONG_PTR *, const HRP_GDIPSTARTUP *, void *);
typedef void(__stdcall *PFN_GdiplusShutdown)(ULONG_PTR);
typedef int (__stdcall *PFN_GdipCreateBitmapFromScan0)(INT, INT, INT, INT, BYTE *, void **);
typedef int (__stdcall *PFN_GdipSaveImageToFile)(void *, const WCHAR *, const HRP_GUID *, const void *);
typedef int (__stdcall *PFN_GdipDisposeImage)(void *);

static HMODULE g_gdiplus;
static PFN_GdiplusStartup p_startup;
static PFN_GdiplusShutdown p_shutdown;
static PFN_GdipCreateBitmapFromScan0 p_create;
static PFN_GdipSaveImageToFile p_save;
static PFN_GdipDisposeImage p_dispose;
static ULONG_PTR g_gdip_token;
static int g_gdip_ready;

#define PIXELFORMAT_32BPP_ARGB 0x0026200Au
static const HRP_GUID CLSID_JPEG =
    { 0x557CF401, 0x1A04, 0x11D3, { 0x9A, 0x73, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E } };
static const HRP_GUID CLSID_PNG =
    { 0x557CF406, 0x1A04, 0x11D3, { 0x9A, 0x73, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E } };
static const HRP_GUID GUID_QUALITY =
    { 0x1D5BE4B5, 0xFA4A, 0x452D, { 0x9C, 0xDD, 0x5D, 0xB3, 0x51, 0x05, 0xE7, 0xEB } };

typedef struct { HRP_GUID Guid; ULONG NumberOfValues; ULONG Type; void *Value; } HRP_ENCPARAM;
typedef struct { UINT Count; HRP_ENCPARAM Parameter[1]; } HRP_ENCPARAMS;

static int hrp_gdip_init(void)
{
    if (g_gdip_ready)
        return 1;
    g_gdiplus = LoadLibraryA("gdiplus.dll");
    if (!g_gdiplus)
        return 0;
    p_startup  = (PFN_GdiplusStartup)GetProcAddress(g_gdiplus, "GdiplusStartup");
    p_shutdown = (PFN_GdiplusShutdown)GetProcAddress(g_gdiplus, "GdiplusShutdown");
    p_create   = (PFN_GdipCreateBitmapFromScan0)GetProcAddress(g_gdiplus, "GdipCreateBitmapFromScan0");
    p_save     = (PFN_GdipSaveImageToFile)GetProcAddress(g_gdiplus, "GdipSaveImageToFile");
    p_dispose  = (PFN_GdipDisposeImage)GetProcAddress(g_gdiplus, "GdipDisposeImage");
    if (!p_startup || !p_shutdown || !p_create || !p_save || !p_dispose)
        return 0;
    HRP_GDIPSTARTUP si;
    memset(&si, 0, sizeof(si));
    si.GdiplusVersion = 1;
    if (p_startup(&g_gdip_token, &si, NULL) != 0)
        return 0;
    g_gdip_ready = 1;
    return 1;
}

/* 把游戏截图缓冲 (X, R, G, B) 转成 GDI+ 的 (B, G, R, A) */
static unsigned char *hrp_to_bgra(const unsigned char *src, int w, int h)
{
    size_t n = (size_t)w * (size_t)h;
    unsigned char *out = (unsigned char *)malloc(n * 4);
    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i++) {
        out[i * 4 + 0] = src[i * 4 + 3]; /* B */
        out[i * 4 + 1] = src[i * 4 + 2]; /* G */
        out[i * 4 + 2] = src[i * 4 + 1]; /* R */
        out[i * 4 + 3] = 0xFF;
    }
    return out;
}

static unsigned char *hrp_encode_image(const unsigned char *bgra, int w, int h,
                                      const HRP_GUID *clsid, int quality, DWORD *out_len)
{
    static LONG seq;
    wchar_t tmp[MAX_PATH];
    wchar_t tmpdir[MAX_PATH];
    void *bmp = NULL;
    unsigned char *jpeg = NULL;
    *out_len = 0;

    if (p_create(w, h, w * 4, PIXELFORMAT_32BPP_ARGB, (BYTE *)bgra, &bmp) != 0 || !bmp)
        return NULL;

    GetTempPathW(MAX_PATH, tmpdir);
    swprintf(tmp, MAX_PATH, L"%shrp_%lu_%dx%d.jpg",
             tmpdir, (unsigned long)GetCurrentProcessId() *
             (unsigned long)InterlockedIncrement(&seq), w, h);

    LONG q = quality;
    HRP_ENCPARAMS params;
    void *params_ptr = NULL;
    if (quality >= 0) {
        memset(&params, 0, sizeof(params));
        params.Count = 1;
        params.Parameter[0].Guid = GUID_QUALITY;
        params.Parameter[0].NumberOfValues = 1;
        params.Parameter[0].Type = 4; /* Long */
        params.Parameter[0].Value = &q;
        params_ptr = &params;
    }

    if (p_save(bmp, tmp, clsid, params_ptr) == 0) {
        HANDLE fh = CreateFileW(tmp, GENERIC_READ, FILE_SHARE_READ, NULL,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD sz = GetFileSize(fh, NULL);
            if (sz > 0 && sz < 8u * 1024u * 1024u) {
                jpeg = (unsigned char *)malloc(sz);
                DWORD got = 0;
                if (jpeg && ReadFile(fh, jpeg, sz, &got, NULL) && got == sz)
                    *out_len = sz;
                else {
                    free(jpeg);
                    jpeg = NULL;
                }
            }
            CloseHandle(fh);
        }
        DeleteFileW(tmp);
    }
    p_dispose(bmp);
    return jpeg;
}

/* ------------------------------------------------------------------ */
/* multipart 组装                                                      */
/* ------------------------------------------------------------------ */
static char *g_boundary = "0xCrItErIoNbOuNdArY";

static int hrp_append_part(unsigned char *body, DWORD cap, DWORD *pos,
                          const char *name, const unsigned char *jpg, DWORD len)
{
    int n = snprintf((char *)body + *pos, cap - *pos,
                     "--%s\r\n"
                     "Content-Disposition: file; name=\"%s\"; filename=\"%s.jpeg\"\r\n"
                     "Content-Type: image/jpeg\r\n"
                     "Content-Length: %lu\r\n\r\n",
                     g_boundary, name, name, (unsigned long)len);
    if (n < 0 || (DWORD)n >= cap - *pos)
        return 0;
    *pos += (DWORD)n;
    if (len > cap - *pos)
        return 0;
    memcpy(body + *pos, jpg, len);
    *pos += len;
    if (cap - *pos < 2)
        return 0;
    body[(*pos)++] = '\r';
    body[(*pos)++] = '\n';
    return 1;
}

/* 找本地 DreamShot 目录下最新的 0 字节 image*.jpg（游戏在组包时刚创建），
 * 只在同名位置写无损 PNG；PNG 完整写出后再删掉那个空占位，
 * 使本机目录里每张照片只留一个 imageN.png。 */
static void hrp_save_local(const unsigned char *png, DWORD png_len)
{
    if (!png || !png_len)
        return;

    wchar_t pictures[MAX_PATH];
    if (SHGetFolderPathW(NULL, 0x0027 /*CSIDL_MYPICTURES*/, NULL, 0, pictures) != S_OK)
        return;

    wchar_t dir[MAX_PATH];
    swprintf(dir, MAX_PATH,
               L"%s\\Criterion Games\\Need For Speed(TM) Most Wanted\\DreamShot",
               pictures);
    dir[MAX_PATH - 1] = 0;

    wchar_t pattern[MAX_PATH];
    swprintf(pattern, MAX_PATH, L"%s\\image*.jpg", dir);
    pattern[MAX_PATH - 1] = 0;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;

    wchar_t best[MAX_PATH] = { 0 };
    ULARGE_INTEGER best_time;
    best_time.QuadPart = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if ((fd.nFileSizeHigh | fd.nFileSizeLow) != 0)
            continue; /* 只认 0 字节占位 */
        ULARGE_INTEGER t;
        t.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        if (t.QuadPart >= best_time.QuadPart) {
            best_time = t;
            swprintf(best, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
            best[MAX_PATH - 1] = 0;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (!best[0])
        return;

    /* 同名改后缀成 .png */
    wchar_t png_path[MAX_PATH];
    wcsncpy(png_path, best, MAX_PATH);
    png_path[MAX_PATH - 1] = 0;
    size_t plen = wcslen(png_path);
    if (plen <= 4)
        return;
    wcscpy(png_path + plen - 4, L".png");

    HANDLE ph = CreateFileW(png_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (ph == INVALID_HANDLE_VALUE)
        return;
    DWORD pw = 0;
    BOOL ok = WriteFile(ph, png, png_len, &pw, NULL);
    CloseHandle(ph);
    if (!ok || pw != png_len) {
        /* PNG 没写完整：删掉半截文件，占位保持原样，避免两头落空 */
        DeleteFileW(png_path);
        return;
    }

    /* 本机只保留 PNG：删掉游戏创建的空 imageN.jpg 占位（上传用的是内存里的请求体，
     * 不读这个文件） */
    DeleteFileW(best);
}

/* ------------------------------------------------------------------ */
/* 照片钩子实现（在游戏主线程、sub_840D00 入口处调用）                   */
/* ------------------------------------------------------------------ */
static void __cdecl hrp_photo_hook(void *pm, void *body, DWORD cap)
{
    if (!pm || !body || cap != BODY_CAP)
        return;
    if (!hrp_gdip_init())
        return;

    unsigned char *base = (unsigned char *)pm;
    void *full = *(void **)(base + PM_FULL);
    DWORD w = *(DWORD *)(base + PM_W);
    DWORD h = *(DWORD *)(base + PM_H);
    void *prev = *(void **)(base + PM_PREVIEW);
    void *thumb = *(void **)(base + PM_THUMB);

    if (!full || w < 64 || h < 64 || w > 4096 || h > 4096)
        return;

    /* 转换通道 */
    unsigned char *bgra_full = hrp_to_bgra((const unsigned char *)full, (int)w, (int)h);
    unsigned char *bgra_prev = NULL, *bgra_thumb = NULL;
    if (prev)
        bgra_prev = hrp_to_bgra((const unsigned char *)prev, PREVIEW_W, PREVIEW_H);
    if (thumb)
        bgra_thumb = hrp_to_bgra((const unsigned char *)thumb, THUMB_W, THUMB_H);

    DWORD len_full = 0, len_prev = 0, len_thumb = 0, len_png = 0;
    unsigned char *jpg_full = bgra_full ? hrp_encode_image(bgra_full, (int)w, (int)h, &CLSID_JPEG, 90, &len_full) : NULL;
    unsigned char *jpg_prev = bgra_prev ? hrp_encode_image(bgra_prev, PREVIEW_W, PREVIEW_H, &CLSID_JPEG, 90, &len_prev) : NULL;
    unsigned char *jpg_thumb = bgra_thumb ? hrp_encode_image(bgra_thumb, THUMB_W, THUMB_H, &CLSID_JPEG, 90, &len_thumb) : NULL;
    unsigned char *png_full = bgra_full ? hrp_encode_image(bgra_full, (int)w, (int)h, &CLSID_PNG, -1, &len_png) : NULL;

    if (!jpg_prev && jpg_full) { /* 回退：小图用同一张 */
        jpg_prev = (unsigned char *)malloc(len_full);
        if (jpg_prev) { memcpy(jpg_prev, jpg_full, len_full); len_prev = len_full; }
    }
    if (!jpg_thumb && jpg_prev) {
        DWORD l = len_prev;
        unsigned char *p = (unsigned char *)malloc(l);
        if (p) { memcpy(p, jpg_prev, l); jpg_thumb = p; len_thumb = l; }
    }

    if (jpg_full && jpg_prev && jpg_thumb) {
        DWORD pos = 0;
        unsigned char *b = (unsigned char *)body;
        int ok = hrp_append_part(b, cap, &pos, "Full", jpg_full, len_full)
              && hrp_append_part(b, cap, &pos, "Preview", jpg_prev, len_prev)
              && hrp_append_part(b, cap, &pos, "Thumb", jpg_thumb, len_thumb);
        if (ok) {
            int n = snprintf((char *)b + pos, cap - pos, "--%s--\r\n", g_boundary);
            if (n > 0 && (DWORD)n < cap - pos) {
                pos += (DWORD)n;
                if (cap > pos)
                    memset(b + pos, 0, cap - pos);
                /* 只留无损 PNG（上传仍然是上面这三段 JPEG） */
                hrp_save_local(png_full, len_png);
            }
        }
    }

    free(bgra_full); free(bgra_prev); free(bgra_thumb);
    free(jpg_full); free(jpg_prev); free(jpg_thumb); free(png_full);
}

/* ------------------------------------------------------------------ */
/* 汇编跳板：保存上下文 → 调 C 钩子 → 恢复 → 跳回原函数                  */
/* ------------------------------------------------------------------ */
static unsigned char *g_fxbuf;     /* 16 字节对齐的 fxsave 区 */
static void *g_hook_fn;
static void *g_trampoline;

static void hrp_build_shim(unsigned char *p)
{
    /* 指令模板（长度 46 字节），占位立即数在固定下标处回填：
       0x00: 60                pushad
       0x01: B8 <fxbuf>        mov eax, fxbuf
       0x06: 0F AE 00          fxsave [eax]
       0x09: 8B 44 24 24       mov eax, [esp+0x24]   ; arg0 = buf
       0x0D: 8B 54 24 28       mov edx, [esp+0x28]   ; arg1 = size
       0x11: 52                push edx
       0x12: 50                push eax
       0x13: 51                push ecx              ; pm
       0x14: B8 <hookfn>       mov eax, hrp_photo_hook
       0x19: FF D0             call eax
       0x1B: 83 C4 0C          add esp, 12
       0x1E: B8 <fxbuf>        mov eax, fxbuf
       0x23: 0F AE 08          fxrstor [eax]
       0x26: 61                popad
       0x27: B8 <trampoline>   mov eax, trampoline
       0x2C: FF E0             jmp eax
    */
    static const unsigned char tmpl[46] = {
        0x60,
        0xB8, 0,0,0,0,
        0x0F, 0xAE, 0x00,
        0x8B, 0x44, 0x24, 0x24,
        0x8B, 0x54, 0x24, 0x28,
        0x52,
        0x50,
        0x51,
        0xB8, 0,0,0,0,
        0xFF, 0xD0,
        0x83, 0xC4, 0x0C,
        0xB8, 0,0,0,0,
        0x0F, 0xAE, 0x08,
        0x61,
        0xB8, 0,0,0,0,
        0xFF, 0xE0
    };
    memcpy(p, tmpl, sizeof(tmpl));
    *(DWORD *)(p + 2)  = (DWORD)(ULONG_PTR)g_fxbuf;
    *(DWORD *)(p + 21) = (DWORD)(ULONG_PTR)g_hook_fn;
    *(DWORD *)(p + 31) = (DWORD)(ULONG_PTR)g_fxbuf;
    *(DWORD *)(p + 40) = (DWORD)(ULONG_PTR)g_trampoline;
}

/* 准备照片挂钩：只分配本进程的跳板/shim 并构造 6 字节补丁，不写游戏内存。
 * 成功返回 1 并填充 patch；失败返回 0（调用方整体放弃，不产生半补丁）。 */
static int hrp_prepare_hook(unsigned char patch[HRP_HOOK_DISPLACED + 1])
{
    const HRP_SITE_SPEC *hook = &HRP_SITES[HRP_SITE_HOOK];
    unsigned char *tramp;
    unsigned char *shim;
    DWORD rel;
    DWORD jump_rel;

    g_fxbuf = (unsigned char *)VirtualAlloc(NULL, 512 + 16, MEM_COMMIT | MEM_RESERVE,
                                            PAGE_READWRITE);
    if (!g_fxbuf)
        return 0;
    g_fxbuf = (unsigned char *)(((ULONG_PTR)g_fxbuf + 15) & ~(ULONG_PTR)15);
    g_hook_fn = (void *)&hrp_photo_hook;

    tramp = (unsigned char *)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE,
                                          PAGE_EXECUTE_READWRITE);
    shim = (unsigned char *)VirtualAlloc(NULL, 128, MEM_COMMIT | MEM_RESERVE,
                                         PAGE_EXECUTE_READWRITE);
    if (!tramp || !shim)
        return 0;
    g_trampoline = tramp;

    /* trampoline：被搬走的原始 6 字节 + jmp 回 0x840D06 */
    memcpy(tramp, hook->orig, HRP_HOOK_DISPLACED);
    rel = (DWORD)(HRP_VA_HOOK_RETURN -
                  ((DWORD)(ULONG_PTR)tramp + HRP_HOOK_DISPLACED + 5));
    tramp[HRP_HOOK_DISPLACED + 0] = 0xE9;
    *(DWORD *)(tramp + HRP_HOOK_DISPLACED + 1) = rel;

    hrp_build_shim(shim);

    jump_rel = (DWORD)((ULONG_PTR)shim - (HRP_VA_HOOK + 5));
    patch[0] = 0xE9;
    memcpy(patch + 1, &jump_rel, 4);
    patch[5] = 0x90;
    return 1;
}

/* 预检 → 计划 → 写入 → 失败回滚。
 *
 * 只有"文件身份是受支持镜像 + 每个补丁点当前是可读的原始/已应用字节"
 * 才会写；任何不符、不可读、VirtualProtect 失败都会在写入前拒绝，
 * 写入阶段失败则逆序恢复本次已写字节。全程静默，不写日志。 */
static int hrp_apply_patches(void)
{
    wchar_t exe[MAX_PATH];
    HRP_IMAGE_FACTS facts;
    char why[192];
    int state[HRP_SITE_COUNT];
    int need[HRP_SITE_COUNT];
    unsigned char hook_patch[HRP_HOOK_DISPLACED + 1];
    HRP_WRITE_SET set;
    int i;

    if (!GetModuleFileNameW(NULL, exe, MAX_PATH))
        return 0;

    /* 1) 文件级：PE32 结构 + 各站点原字节 + 整文件 SHA-256 */
    if (!hrp_verify_image_file(exe, &facts, why, sizeof(why)))
        return 0;

    /* 2) 内存级：逐点确认可读，且只接受"原始"或"已应用" */
    for (i = 0; i < HRP_SITE_COUNT; i++) {
        state[i] = hrp_mem_site_state(&HRP_SITES[i]);
        if (state[i] == HRP_SITE_UNREADABLE || state[i] == HRP_SITE_MISMATCH)
            return 0;
    }
    /* 状态一致性：FIX2 已跳转但洞穴仍是 0，说明是别人改的，拒绝 */
    if (state[HRP_SITE_FIX2] == HRP_SITE_APPLIED &&
        state[HRP_SITE_CAVE] == HRP_SITE_ORIGINAL)
        return 0;
    /* 同上：pl_count 已跳转但 pl_cave 仍是 0 */
    if (state[HRP_SITE_PL_COUNT] == HRP_SITE_APPLIED &&
        state[HRP_SITE_PL_CAVE] == HRP_SITE_ORIGINAL)
        return 0;

    /* 3) 计划（幂等：已是目标字节的跳过） */
    memset(need, 0, sizeof(need));
    need[HRP_SITE_FIX1A] = (state[HRP_SITE_FIX1A] == HRP_SITE_ORIGINAL);
    need[HRP_SITE_FIX1B] = (state[HRP_SITE_FIX1B] == HRP_SITE_ORIGINAL);
    if (state[HRP_SITE_FIX2] == HRP_SITE_ORIGINAL) {
        need[HRP_SITE_FIX2] = 1;
        need[HRP_SITE_CAVE] = (state[HRP_SITE_CAVE] == HRP_SITE_ORIGINAL);
    }
    need[HRP_SITE_HOOK] = (state[HRP_SITE_HOOK] == HRP_SITE_ORIGINAL);

    /* 单人赛程清单：三处原地补丁 + 一处代码洞跳转 */
    need[HRP_SITE_PL_MENU]   = (state[HRP_SITE_PL_MENU] == HRP_SITE_ORIGINAL);
    need[HRP_SITE_PL_CANCEL] = (state[HRP_SITE_PL_CANCEL] == HRP_SITE_ORIGINAL);
    need[HRP_SITE_PL_MEET]   = (state[HRP_SITE_PL_MEET] == HRP_SITE_ORIGINAL);
    if (state[HRP_SITE_PL_COUNT] == HRP_SITE_ORIGINAL) {
        need[HRP_SITE_PL_COUNT] = 1;
        need[HRP_SITE_PL_CAVE] = (state[HRP_SITE_PL_CAVE] == HRP_SITE_ORIGINAL);
    }

    /* 线上同步 60 Hz：两处独立的原地补丁，互不依赖 */
    need[HRP_SITE_SYNC_MASK] = (state[HRP_SITE_SYNC_MASK] == HRP_SITE_ORIGINAL);
    need[HRP_SITE_SYNC_EXCL] = (state[HRP_SITE_SYNC_EXCL] == HRP_SITE_ORIGINAL);

    if (!need[HRP_SITE_FIX1A] && !need[HRP_SITE_FIX1B] &&
        !need[HRP_SITE_FIX2] && !need[HRP_SITE_HOOK] &&
        !need[HRP_SITE_PL_MENU] && !need[HRP_SITE_PL_CANCEL] &&
        !need[HRP_SITE_PL_MEET] && !need[HRP_SITE_PL_COUNT] &&
        !need[HRP_SITE_SYNC_MASK] && !need[HRP_SITE_SYNC_EXCL])
        return 1;                       /* 已全部就绪 */

    /* 4) 挂钩要先有跳板/shim；分配失败整体放弃（此时尚未写游戏内存） */
    if (need[HRP_SITE_HOOK] && !hrp_prepare_hook(hook_patch))
        return 0;

    /* 5) 依序写入，任一步失败逆序回滚 */
    set.count = 0;
    if (need[HRP_SITE_CAVE] &&
        !hrp_write_tracked(&set, HRP_VA_CAVE, HRP_SITES[HRP_SITE_CAVE].orig,
                          HRP_SITES[HRP_SITE_CAVE].applied, HRP_CAVE_LEN))
        goto rollback;
    if (need[HRP_SITE_FIX2] &&
        !hrp_write_tracked(&set, HRP_VA_FIX2, HRP_SITES[HRP_SITE_FIX2].orig,
                          HRP_SITES[HRP_SITE_FIX2].applied, 7))
        goto rollback;
    if (need[HRP_SITE_FIX1A] &&
        !hrp_write_tracked(&set, HRP_VA_FIX1A, HRP_SITES[HRP_SITE_FIX1A].orig,
                          HRP_SITES[HRP_SITE_FIX1A].applied, 5))
        goto rollback;
    if (need[HRP_SITE_FIX1B] &&
        !hrp_write_tracked(&set, HRP_VA_FIX1B, HRP_SITES[HRP_SITE_FIX1B].orig,
                          HRP_SITES[HRP_SITE_FIX1B].applied, 6))
        goto rollback;
    if (need[HRP_SITE_HOOK] &&
        !hrp_write_tracked(&set, HRP_VA_HOOK, HRP_SITES[HRP_SITE_HOOK].orig,
                          hook_patch, HRP_HOOK_DISPLACED))
        goto rollback;
    /* 单人赛程清单：代码洞必须先进去，再让 pl_count 跳过来 */
    if (need[HRP_SITE_PL_CAVE] &&
        !hrp_write_tracked(&set, HRP_VA_PL_CAVE, HRP_SITES[HRP_SITE_PL_CAVE].orig,
                          HRP_SITES[HRP_SITE_PL_CAVE].applied, HRP_PL_CAVE_LEN))
        goto rollback;
    if (need[HRP_SITE_PL_COUNT] &&
        !hrp_write_tracked(&set, HRP_VA_PL_COUNT, HRP_SITES[HRP_SITE_PL_COUNT].orig,
                          HRP_SITES[HRP_SITE_PL_COUNT].applied, 6))
        goto rollback;
    if (need[HRP_SITE_PL_MENU] &&
        !hrp_write_tracked(&set, HRP_VA_PL_MENU, HRP_SITES[HRP_SITE_PL_MENU].orig,
                          HRP_SITES[HRP_SITE_PL_MENU].applied, 2))
        goto rollback;
    if (need[HRP_SITE_PL_CANCEL] &&
        !hrp_write_tracked(&set, HRP_VA_PL_CANCEL, HRP_SITES[HRP_SITE_PL_CANCEL].orig,
                          HRP_SITES[HRP_SITE_PL_CANCEL].applied, 7))
        goto rollback;
    if (need[HRP_SITE_PL_MEET] &&
        !hrp_write_tracked(&set, HRP_VA_PL_MEET, HRP_SITES[HRP_SITE_PL_MEET].orig,
                          HRP_SITES[HRP_SITE_PL_MEET].applied, 2))
        goto rollback;
    /* 线上同步 60 Hz：掩码在前、取消排除在后，两者独立 */
    if (need[HRP_SITE_SYNC_MASK] &&
        !hrp_write_tracked(&set, HRP_VA_SYNC_MASK, HRP_SITES[HRP_SITE_SYNC_MASK].orig,
                          HRP_SITES[HRP_SITE_SYNC_MASK].applied, HRP_SYNC_MASK_LEN))
        goto rollback;
    if (need[HRP_SITE_SYNC_EXCL] &&
        !hrp_write_tracked(&set, HRP_VA_SYNC_EXCL, HRP_SITES[HRP_SITE_SYNC_EXCL].orig,
                          HRP_SITES[HRP_SITE_SYNC_EXCL].applied, HRP_SYNC_EXCL_LEN))
        goto rollback;
    return 1;

rollback:
    hrp_rollback_all(&set);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 启动线程                                                            */
/* ------------------------------------------------------------------ */
static int hrp_is_target_process(void)
{
    char exe[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    const char *name = strrchr(exe, '\\');
    name = name ? name + 1 : exe;
    if (_stricmp(name, "NFS13.exe") != 0)
        return 0;
    /* Remove_DRM 版固定加载基址；真正的身份校验在 hrp_apply_patches() */
    if ((ULONG_PTR)GetModuleHandleA(NULL) != (ULONG_PTR)0x400000)
        return 0;
    return 1;
}

static DWORD WINAPI hrp_boot(LPVOID unused)
{
    (void)unused;
    Sleep(500); /* 等游戏完成基本初始化 */
    if (!hrp_is_target_process())
        return 0;
    hrp_apply_patches();
    hr_overlay_start();
    return 0;
}

/* ------------------------------------------------------------------ */
/* dinput8 转发                                                        */
/* ------------------------------------------------------------------ */
static HMODULE g_real_dinput8;

static FARPROC hrp_real(const char *name)
{
    if (!g_real_dinput8) {
        wchar_t sysdir[MAX_PATH];
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(sysdir, MAX_PATH);
        swprintf(path, MAX_PATH, L"%s\\dinput8.dll", sysdir);
        path[MAX_PATH - 1] = 0;
        g_real_dinput8 = LoadLibraryW(path);
    }
    return g_real_dinput8 ? GetProcAddress(g_real_dinput8, name) : NULL;
}

HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riid,
                                  LPVOID *ppvOut, LPUNKNOWN punkOuter)
{
    typedef HRESULT (WINAPI *FN)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
    FN fn = (FN)hrp_real("DirectInput8Create");
    if (!fn)
        return E_FAIL;
    return fn(hinst, dwVersion, riid, ppvOut, punkOuter);
}

HRESULT WINAPI DllCanUnloadNow(void)
{
    typedef HRESULT (WINAPI *FN)(void);
    FN fn = (FN)hrp_real("DllCanUnloadNow");
    return fn ? fn() : S_FALSE;
}

HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv)
{
    typedef HRESULT (WINAPI *FN)(REFCLSID, REFIID, LPVOID *);
    FN fn = (FN)hrp_real("DllGetClassObject");
    return fn ? fn(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllRegisterServer(void)
{
    typedef HRESULT (WINAPI *FN)(void);
    FN fn = (FN)hrp_real("DllRegisterServer");
    return fn ? fn() : E_FAIL;
}

HRESULT WINAPI DllUnregisterServer(void)
{
    typedef HRESULT (WINAPI *FN)(void);
    FN fn = (FN)hrp_real("DllUnregisterServer");
    return fn ? fn() : E_FAIL;
}

/* ------------------------------------------------------------------ */
/* DllMain                                                             */
/* ------------------------------------------------------------------ */
BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        HANDLE th = CreateThread(NULL, 0, hrp_boot, NULL, 0, NULL);
        if (th)
            CloseHandle(th);
    }
    return TRUE;
}
