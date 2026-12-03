/* hr_patch_verify.c —— 目标镜像身份与补丁点预检实现（R22）
 *
 * 设计：
 *   - 文件级：PE32 结构 → 各补丁点原字节 → 整文件 SHA-256，全部只读；
 *   - 内存级：VirtualQuery 逐页确认可读，再判"原始/已应用/不符"；
 *   - 写入：先比对期望原字节，成功才写并记录原字节；失败不改变内存；
 *   - 回滚：逆序恢复记录过的写入。
 * 失败一律返回 0，不写日志、不弹窗（调用方保持静默）。
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hr_patch_verify.h"

const unsigned char HRP_SUPPORTED_SHA256[HRP_STRUCT_SHA256_LEN] = {
    0x38, 0x0B, 0x9A, 0xFE, 0xBA, 0x7D, 0xC0, 0xAD,
    0x5B, 0x23, 0x8D, 0xD7, 0xEA, 0x42, 0x8A, 0xCB,
    0x6D, 0x07, 0x97, 0x57, 0xFB, 0x8E, 0xD7, 0x86,
    0x81, 0x40, 0xC2, 0x8F, 0x49, 0x8F, 0x38, 0x77
};

/* 原始字节（受支持镜像） */
static const unsigned char ORIG_HOOK[6] = { 0x81, 0xEC, 0x04, 0x0C, 0x00, 0x00 };
static const unsigned char ORIG_FIX1A[5] = { 0x3B, 0xAE, 0xA4, 0x06, 0x00 };
static const unsigned char ORIG_FIX1B[6] = { 0x8B, 0x8E, 0xA4, 0x06, 0x00, 0x00 };
static const unsigned char ORIG_FIX2[7] = { 0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08 };

/* 目标字节（FixCrash_V2 与照片挂钩；与 docs 记录一致） */
static const unsigned char NEW_FIX1A[5] = { 0xE9, 0x7B, 0x10, 0x8C, 0x00 };
static const unsigned char NEW_FIX1B[6] = { 0xE9, 0x40, 0x10, 0x8C, 0x00, 0x90 };
static const unsigned char NEW_FIX2[7] = { 0xE9, 0x7B, 0x9A, 0x31, 0x00, 0x90, 0x90 };

/* 0xF81F00 起 101 字节（0x65）代码洞；加载时该处是 .text 虚拟填充的 0 */
static const unsigned char NEW_CAVE[HRP_CAVE_LEN] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08, 0x85, 0xF6, 0x74, 0x05, 0xE9,
    0x77, 0x65, 0xCE, 0xFF, 0x31, 0xC0, 0xE9, 0x99, 0x65, 0xCE, 0xFF, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0xBE, 0xA4, 0x06,
    0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x0F, 0x83, 0x0B, 0x00, 0x00, 0x00,
    0x8B, 0x8E, 0xA4, 0x06, 0x00, 0x00, 0xE9, 0xA6, 0xEF, 0x73, 0xFF, 0xE9,
    0x37, 0xF0, 0x73, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x8B, 0x96, 0xA4, 0x06, 0x00, 0x00, 0x83, 0xFA, 0x64, 0x76, 0x05, 0xBA,
    0x64, 0x00, 0x00, 0x00, 0x3B, 0xEA, 0x0F, 0x82, 0x54, 0xEF, 0x73, 0xFF,
    0xE9, 0x76, 0xEF, 0x73, 0xFF
};

static const unsigned char ORIG_CAVE[HRP_CAVE_LEN] = { 0 };

/* —— 单人赛程清单：四处补丁 —— */
/* 0x7126D9: jle 0x7126FA（人数<=1 -> 返回 false） */
static const unsigned char ORIG_PL_MENU[2]   = { 0x7E, 0x1F };
static const unsigned char NEW_PL_MENU[2]    = { 0x90, 0x90 };
/* 0x6764FE: push 1; call CancelPlaylist（reason=1 = 人數不足） */
static const unsigned char ORIG_PL_CANCEL[7] = { 0x6A, 0x01, 0xE8, 0xFB, 0xF9, 0x07, 0x00 };
static const unsigned char NEW_PL_CANCEL[7]  = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
/* 0x7606B9: jl 0x7606D8（已到 < 应到就继续等） */
static const unsigned char ORIG_PL_MEET[2]   = { 0x7C, 0x1D };
static const unsigned char NEW_PL_MEET[2]    = { 0x90, 0x90 };
/* 0x6D125C: inc [esi+0xA6A0] -> jmp 0xF81F80 */
static const unsigned char ORIG_PL_COUNT[6]  = { 0xFF, 0x86, 0xA0, 0xA6, 0x00, 0x00 };
static const unsigned char NEW_PL_COUNT[6]   = { 0xE9, 0x1F, 0x0D, 0x8B, 0x00, 0x90 };
/* 0xF81F80: mov dword ptr [esi+0xA6A0], 2 ; jmp 0x6D1262
 * 相对位移是常量：0xF81F80 - 0x6D1261 = 0x8B0D1F；
 * 0x6D1262 - 0xF81F8F = -0x8B0D2D。两处都写死，改地址必须同步重算。 */
static const unsigned char ORIG_PL_CAVE[HRP_PL_CAVE_LEN] = { 0 };
static const unsigned char NEW_PL_CAVE[HRP_PL_CAVE_LEN] = {
    0xC7, 0x86, 0xA0, 0xA6, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0xE9, 0xD3, 0xF2, 0x74, 0xFF
};

/* —— 线上同步 60 Hz：两处补丁（2026-11-30，§40） —— */
/* 0x589411: mov edi,1 ; shl di,cl  ->  mov edi,0FFFh ; nop; nop; nop
 * 让记录 +8 的"收件人掩码"从 1<<当前槽位 变成全槽位，
 * 收集器 sub_A87940 于是对每个存在的 peer 各投一份。 */
static const unsigned char ORIG_SYNC_MASK[HRP_SYNC_MASK_LEN] = {
    0xBF, 0x01, 0x00, 0x00, 0x00, 0x66, 0xD3, 0xE7
};
static const unsigned char NEW_SYNC_MASK[HRP_SYNC_MASK_LEN] = {
    0xBF, 0xFF, 0x0F, 0x00, 0x00, 0x90, 0x90, 0x90
};
/* 0x6ABC7B: mov eax,[esi+2F488]（上次服务的槽位）-> mov eax,-1
 * 取消"同一槽位不得连续被服务"的排除；2 人房靠它才能每步都产记录。 */
static const unsigned char ORIG_SYNC_EXCL[HRP_SYNC_EXCL_LEN] = {
    0x8B, 0x86, 0x88, 0xF4, 0x02, 0x00
};
static const unsigned char NEW_SYNC_EXCL[HRP_SYNC_EXCL_LEN] = {
    0xB8, 0xFF, 0xFF, 0xFF, 0xFF, 0x90
};

const HRP_SITE_SPEC HRP_SITES[HRP_SITE_COUNT] = {
    { "hook",      HRP_VA_HOOK,      ORIG_HOOK,      6,               NULL,        0 },
    { "fix1a",     HRP_VA_FIX1A,     ORIG_FIX1A,     5,               NEW_FIX1A,   5 },
    { "fix1b",     HRP_VA_FIX1B,     ORIG_FIX1B,     6,               NEW_FIX1B,   6 },
    { "fix2",      HRP_VA_FIX2,      ORIG_FIX2,      7,               NEW_FIX2,    7 },
    { "cave",      HRP_VA_CAVE,      ORIG_CAVE,      HRP_CAVE_LEN,     NEW_CAVE,    HRP_CAVE_LEN },
    { "pl_menu",   HRP_VA_PL_MENU,   ORIG_PL_MENU,   2,               NEW_PL_MENU, 2 },
    { "pl_cancel", HRP_VA_PL_CANCEL, ORIG_PL_CANCEL, 7,               NEW_PL_CANCEL, 7 },
    { "pl_meet",   HRP_VA_PL_MEET,   ORIG_PL_MEET,   2,               NEW_PL_MEET, 2 },
    { "pl_count",  HRP_VA_PL_COUNT,  ORIG_PL_COUNT,  6,               NEW_PL_COUNT, 6 },
    { "pl_cave",   HRP_VA_PL_CAVE,   ORIG_PL_CAVE,   HRP_PL_CAVE_LEN,  NEW_PL_CAVE, HRP_PL_CAVE_LEN },
    { "sync_mask", HRP_VA_SYNC_MASK, ORIG_SYNC_MASK, HRP_SYNC_MASK_LEN, NEW_SYNC_MASK, HRP_SYNC_MASK_LEN },
    { "sync_excl", HRP_VA_SYNC_EXCL, ORIG_SYNC_EXCL, HRP_SYNC_EXCL_LEN, NEW_SYNC_EXCL, HRP_SYNC_EXCL_LEN }
};

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */
static void hrp_set_why(char *why, UINT why_len, const char *fmt, ...)
{
    va_list ap;
    if (!why || why_len == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(why, (size_t)why_len, fmt, ap);
    va_end(ap);
    why[why_len - 1] = 0;
}

static HANDLE hrp_open_read(const wchar_t *path)
{
    return CreateFileW(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

static int hrp_read_at(HANDLE h, DWORD offset, void *buf, DWORD len)
{
    LARGE_INTEGER li;
    DWORD got = 0;
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN))
        return 0;
    return ReadFile(h, buf, len, &got, NULL) && got == len;
}

static DWORD hrp_section_span(const HRP_SECTION *s)
{
    return s->vsize > s->raw_size ? s->vsize : s->raw_size;
}

static const HRP_SECTION *hrp_find_section(const HRP_IMAGE_FACTS *facts, DWORD rva,
                                         DWORD *delta)
{
    int i;
    for (i = 0; i < (int)facts->section_count; i++) {
        const HRP_SECTION *s = &facts->sections[i];
        if (rva >= s->va && rva - s->va < hrp_section_span(s)) {
            if (delta)
                *delta = rva - s->va;
            return s;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* SHA-256（CryptoAPI，CSP 不可用时一律失败关闭）                       */
/* ------------------------------------------------------------------ */
static int hrp_sha256_begin(HCRYPTPROV *prov, HCRYPTHASH *hash)
{
    if (!CryptAcquireContextW(prov, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return 0;
    if (!CryptCreateHash(*prov, CALG_SHA_256, 0, 0, hash)) {
        CryptReleaseContext(*prov, 0);
        *prov = 0;
        return 0;
    }
    return 1;
}

static void hrp_sha256_abort(HCRYPTPROV prov, HCRYPTHASH hash)
{
    if (hash)
        CryptDestroyHash(hash);
    if (prov)
        CryptReleaseContext(prov, 0);
}

static int hrp_sha256_finish(HCRYPTPROV prov, HCRYPTHASH hash,
                            unsigned char out[HRP_STRUCT_SHA256_LEN])
{
    DWORD len = HRP_STRUCT_SHA256_LEN;
    int ok = CryptGetHashParam(hash, HP_HASHVAL, out, &len, 0) && len == HRP_STRUCT_SHA256_LEN;
    hrp_sha256_abort(prov, hash);
    return ok;
}

int hrp_sha256_buf(const void *data, size_t len, unsigned char out[HRP_STRUCT_SHA256_LEN])
{
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    if (!hrp_sha256_begin(&prov, &hash))
        return 0;
    if (!CryptHashData(hash, (const BYTE *)data, (DWORD)len, 0)) {
        hrp_sha256_abort(prov, hash);
        return 0;
    }
    return hrp_sha256_finish(prov, hash, out);
}

int hrp_sha256_file(const wchar_t *path, unsigned char out[HRP_STRUCT_SHA256_LEN],
                   char *why, UINT why_len)
{
    HANDLE h;
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    unsigned char buf[64 * 1024];
    DWORD got = 0;
    int ok = 1;

    h = hrp_open_read(path);
    if (h == INVALID_HANDLE_VALUE) {
        hrp_set_why(why, why_len, "cannot open image for hashing");
        return 0;
    }
    if (!hrp_sha256_begin(&prov, &hash)) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "CryptoAPI SHA-256 unavailable");
        return 0;
    }
    for (;;) {
        if (!ReadFile(h, buf, (DWORD)sizeof(buf), &got, NULL)) {
            hrp_set_why(why, why_len, "read error while hashing");
            ok = 0;
            break;
        }
        if (got == 0)
            break;
        if (!CryptHashData(hash, buf, got, 0)) {
            hrp_set_why(why, why_len, "hash update failed");
            ok = 0;
            break;
        }
    }
    CloseHandle(h);
    if (ok)
        ok = hrp_sha256_finish(prov, hash, out);
    else
        hrp_sha256_abort(prov, hash);
    if (!ok && why && why_len && !why[0])
        hrp_set_why(why, why_len, "hash finish failed");
    return ok;
}

int hrp_verify_file_sha256(const wchar_t *path, char *why, UINT why_len)
{
    HANDLE h;
    LARGE_INTEGER size;
    unsigned char digest[HRP_STRUCT_SHA256_LEN];
    int i;

    if (why && why_len)
        why[0] = 0;
    h = hrp_open_read(path);
    if (h == INVALID_HANDLE_VALUE) {
        hrp_set_why(why, why_len, "cannot open image");
        return 0;
    }
    if (!GetFileSizeEx(h, &size)) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "cannot query image size");
        return 0;
    }
    CloseHandle(h);
    if (size.QuadPart != (LONGLONG)HRP_SUPPORTED_FILE_SIZE) {
        hrp_set_why(why, why_len,
                   "file size %lld != supported %u",
                   (long long)size.QuadPart, HRP_SUPPORTED_FILE_SIZE);
        return 0;
    }
    if (!hrp_sha256_file(path, digest, why, why_len))
        return 0;
    for (i = 0; i < HRP_STRUCT_SHA256_LEN; i++) {
        if (digest[i] != HRP_SUPPORTED_SHA256[i]) {
            hrp_set_why(why, why_len, "SHA-256 does not match the supported image");
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* PE 结构                                                             */
/* ------------------------------------------------------------------ */
int hrp_parse_image_file(const wchar_t *path, HRP_IMAGE_FACTS *facts,
                        char *why, UINT why_len)
{
    HANDLE h;
    unsigned char hdr[0x1000];
    LARGE_INTEGER file_size;
    DWORD e_lfanew, opt, table;
    WORD nsec, optsz;
    int i;

    if (why && why_len)
        why[0] = 0;
    if (!facts) {
        hrp_set_why(why, why_len, "internal: null facts");
        return 0;
    }
    memset(facts, 0, sizeof(*facts));
    h = hrp_open_read(path);
    if (h == INVALID_HANDLE_VALUE) {
        hrp_set_why(why, why_len, "cannot open image");
        return 0;
    }
    if (!GetFileSizeEx(h, &file_size)) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "cannot query image size");
        return 0;
    }
    if (file_size.QuadPart <= 0) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "empty image");
        return 0;
    }
    if (!hrp_read_at(h, 0, hdr, (DWORD)sizeof(hdr))) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "cannot read PE headers");
        return 0;
    }

    if (hdr[0] != 'M' || hdr[1] != 'Z') {
        CloseHandle(h);
        hrp_set_why(why, why_len, "not an MZ image");
        return 0;
    }
    e_lfanew = *(const DWORD *)(hdr + 0x3C);
    if (e_lfanew < 0x40 || e_lfanew > sizeof(hdr) - 24) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "bad e_lfanew 0x%lX", (unsigned long)e_lfanew);
        return 0;
    }
    if (memcmp(hdr + e_lfanew, "PE\0\0", 4) != 0) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "missing PE signature");
        return 0;
    }
    opt = e_lfanew + 24;
    nsec = *(const WORD *)(hdr + e_lfanew + 6);
    optsz = *(const WORD *)(hdr + e_lfanew + 20);
    if (optsz < 96 || opt + optsz > sizeof(hdr)) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "bad optional header size %u", (unsigned)optsz);
        return 0;
    }
    if (*(const WORD *)(hdr + opt) != 0x10B) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "not PE32 (magic 0x%X)",
                   (unsigned)*(const WORD *)(hdr + opt));
        return 0;
    }
    if (nsec < 1 || nsec > HRP_MAX_SECTIONS) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "bad section count %u", (unsigned)nsec);
        return 0;
    }
    table = opt + optsz;
    if (table + (DWORD)nsec * 40u > sizeof(hdr)) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "section table outside header window");
        return 0;
    }
    if (*(const WORD *)(hdr + e_lfanew + 4) != 0x014C) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "machine 0x%X is not i386",
                   (unsigned)*(const WORD *)(hdr + e_lfanew + 4));
        return 0;
    }

    facts->file_size = (DWORD)file_size.QuadPart;
    facts->pe_magic = *(const WORD *)(hdr + opt);
    facts->machine = *(const WORD *)(hdr + e_lfanew + 4);
    facts->image_base = *(const DWORD *)(hdr + opt + 28);
    facts->size_of_image = *(const DWORD *)(hdr + opt + 56);
    facts->size_of_headers = *(const DWORD *)(hdr + opt + 60);
    facts->entry_rva = *(const DWORD *)(hdr + opt + 16);
    facts->section_count = nsec;

    if (facts->image_base != HRP_IMAGE_BASE) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "image base 0x%lX != 0x%lX",
                   (unsigned long)facts->image_base, (unsigned long)HRP_IMAGE_BASE);
        return 0;
    }
    if (facts->size_of_image == 0 ||
        facts->size_of_image > 0x40000000u) {
        CloseHandle(h);
        hrp_set_why(why, why_len, "bad SizeOfImage 0x%lX",
                   (unsigned long)facts->size_of_image);
        return 0;
    }
    {
        DWORD size_of_headers = facts->size_of_headers;
        if (size_of_headers == 0 || size_of_headers > sizeof(hdr)) {
            CloseHandle(h);
            hrp_set_why(why, why_len, "SizeOfHeaders 0x%lX outside 4 KiB",
                       (unsigned long)size_of_headers);
            return 0;
        }
        if (size_of_headers > facts->file_size) {
            CloseHandle(h);
            hrp_set_why(why, why_len, "truncated image (headers beyond EOF)");
            return 0;
        }
    }

    for (i = 0; i < (int)nsec; i++) {
        const unsigned char *p = hdr + table + (DWORD)i * 40u;
        HRP_SECTION *s = &facts->sections[i];
        memcpy(s->name, p, 8);
        s->name[8] = 0;
        s->vsize = *(const DWORD *)(p + 8);
        s->va = *(const DWORD *)(p + 12);
        s->raw_size = *(const DWORD *)(p + 16);
        s->raw_ptr = *(const DWORD *)(p + 20);
        s->flags = *(const DWORD *)(p + 36);
        if (s->vsize == 0) {
            CloseHandle(h);
            hrp_set_why(why, why_len, "section %d has zero VirtualSize", i);
            return 0;
        }
        if (s->va >= facts->size_of_image ||
            s->va + hrp_section_span(s) > facts->size_of_image) {
            CloseHandle(h);
            hrp_set_why(why, why_len, "section %d outside SizeOfImage", i);
            return 0;
        }
        if (s->raw_size != 0 &&
            (s->raw_ptr > facts->file_size ||
             s->raw_size > facts->file_size - s->raw_ptr)) {
            CloseHandle(h);
            hrp_set_why(why, why_len, "section %d raw data beyond EOF", i);
            return 0;
        }
    }
    CloseHandle(h);
    return 1;
}

int hrp_image_rva_to_file(const HRP_IMAGE_FACTS *facts, DWORD rva,
                         DWORD *file_offset, int *file_backed)
{
    DWORD delta = 0;
    const HRP_SECTION *s;

    if (!facts)
        return 0;
    if (rva < 0x1000) {                    /* 头部（SizeOfHeaders 已校验 <= 4 KiB） */
        if (file_offset)
            *file_offset = rva;
        if (file_backed)
            *file_backed = 1;
        return 1;
    }
    s = hrp_find_section(facts, rva, &delta);
    if (!s)
        return 0;
    if (delta < s->raw_size) {
        if (file_offset)
            *file_offset = s->raw_ptr + delta;
        if (file_backed)
            *file_backed = 1;
    } else {
        if (file_offset)
            *file_offset = 0;
        if (file_backed)
            *file_backed = 0;
    }
    return 1;
}

int hrp_verify_site_bytes_file(const wchar_t *path, const HRP_IMAGE_FACTS *facts,
                              char *why, UINT why_len)
{
    HANDLE h;
    int i;

    if (why && why_len)
        why[0] = 0;
    if (!facts) {
        hrp_set_why(why, why_len, "internal: null facts");
        return 0;
    }
    h = hrp_open_read(path);
    if (h == INVALID_HANDLE_VALUE) {
        hrp_set_why(why, why_len, "cannot open image");
        return 0;
    }
    for (i = 0; i < HRP_SITE_COUNT; i++) {
        const HRP_SITE_SPEC *site = &HRP_SITES[i];
        DWORD rva = site->va - HRP_IMAGE_BASE;
        DWORD delta = 0, offset = 0;
        const HRP_SECTION *s;
        int file_backed = 0;

        if (site->va < HRP_IMAGE_BASE) {
            hrp_set_why(why, why_len, "%s: VA below image base", site->name);
            CloseHandle(h);
            return 0;
        }
        s = hrp_find_section(facts, rva, &delta);
        if (!s) {
            hrp_set_why(why, why_len, "%s: RVA 0x%lX outside every section",
                       site->name, (unsigned long)rva);
            CloseHandle(h);
            return 0;
        }
        if (!(s->flags & IMAGE_SCN_MEM_EXECUTE)) {
            hrp_set_why(why, why_len, "%s: section %s is not executable",
                       site->name, s->name);
            CloseHandle(h);
            return 0;
        }
        if (delta + site->orig_len > hrp_section_span(s)) {
            hrp_set_why(why, why_len, "%s: patch run crosses section %s end",
                       site->name, s->name);
            CloseHandle(h);
            return 0;
        }
        if (!hrp_image_rva_to_file(facts, rva, &offset, &file_backed)) {
            hrp_set_why(why, why_len, "%s: cannot map RVA to file offset", site->name);
            CloseHandle(h);
            return 0;
        }
        if (file_backed) {
            unsigned char cur[HRP_MAX_WRITE_BYTES];
            if (delta + site->orig_len > s->raw_size) {
                hrp_set_why(why, why_len, "%s: straddles raw/virtual boundary",
                           site->name);
                CloseHandle(h);
                return 0;
            }
            if (!hrp_read_at(h, offset, cur, site->orig_len)) {
                hrp_set_why(why, why_len, "%s: cannot read image bytes", site->name);
                CloseHandle(h);
                return 0;
            }
            if (memcmp(cur, site->orig, site->orig_len) != 0) {
                hrp_set_why(why, why_len, "%s: original bytes differ", site->name);
                CloseHandle(h);
                return 0;
            }
        } else {
            /* 虚拟填充：文件里没有数据，加载时按 0 填充，原始字节必须全 0 */
            DWORD k;
            for (k = 0; k < site->orig_len; k++) {
                if (site->orig[k] != 0) {
                    hrp_set_why(why, why_len,
                               "%s: expects non-zero bytes in virtual padding",
                               site->name);
                    CloseHandle(h);
                    return 0;
                }
            }
        }
    }
    CloseHandle(h);
    return 1;
}

int hrp_verify_image_file(const wchar_t *path, HRP_IMAGE_FACTS *facts,
                         char *why, UINT why_len)
{
    char stage[192];

    if (why && why_len)
        why[0] = 0;
    if (!hrp_parse_image_file(path, facts, stage, sizeof(stage))) {
        hrp_set_why(why, why_len, "structure: %s", stage);
        return 0;
    }
    if (!hrp_verify_site_bytes_file(path, facts, stage, sizeof(stage))) {
        hrp_set_why(why, why_len, "site bytes: %s", stage);
        return 0;
    }
    if (!hrp_verify_file_sha256(path, stage, sizeof(stage))) {
        hrp_set_why(why, why_len, "identity: %s", stage);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 内存侧                                                              */
/* ------------------------------------------------------------------ */
static int hrp_mem_range_readable(ULONG_PTR va, DWORD len)
{
    ULONG_PTR cur = va;
    ULONG_PTR end = va + len;

    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi;
        ULONG_PTR region_end;

        if (!VirtualQuery((LPCVOID)cur, &mbi, sizeof(mbi)))
            return 0;
        if (mbi.State != MEM_COMMIT)
            return 0;
        if (mbi.Protect == 0 || mbi.Protect == PAGE_NOACCESS ||
            (mbi.Protect & PAGE_GUARD))
            return 0;
        region_end = (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;
        if (region_end <= cur)
            return 0;
        cur = region_end;
    }
    return 1;
}

int hrp_mem_site_state(const HRP_SITE_SPEC *site)
{
    const unsigned char *p;

    if (!site || site->orig_len == 0 || site->orig_len > HRP_MAX_WRITE_BYTES)
        return HRP_SITE_UNREADABLE;
    if (!hrp_mem_range_readable((ULONG_PTR)site->va, site->orig_len))
        return HRP_SITE_UNREADABLE;
    p = (const unsigned char *)(ULONG_PTR)site->va;

    if (site->applied == NULL) {
        /* 动态形态（照片挂钩）：已应用 = 首字节 E9、第 6 字节 90 */
        if (site->orig_len >= 6 && p[0] == 0xE9 && p[5] == 0x90)
            return HRP_SITE_APPLIED;
        return memcmp(p, site->orig, site->orig_len) == 0
                   ? HRP_SITE_ORIGINAL : HRP_SITE_MISMATCH;
    }
    if (site->applied && site->applied_len == site->orig_len &&
        memcmp(p, site->applied, site->orig_len) == 0)
        return HRP_SITE_APPLIED;
    if (memcmp(p, site->orig, site->orig_len) == 0)
        return HRP_SITE_ORIGINAL;
    return HRP_SITE_MISMATCH;
}

int hrp_write_tracked(HRP_WRITE_SET *set, DWORD va,
                     const unsigned char *expect_old, const void *data, DWORD len)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD old_prot = 0, tmp_prot = 0;
    unsigned char *p = (unsigned char *)(ULONG_PTR)va;
    HRP_WRITE_RECORD *rec;
    int ok;

    if (!set || !expect_old || !data)
        return 0;
    if (len == 0 || len > HRP_MAX_WRITE_BYTES)
        return 0;
    if (set->count < 0 || set->count >= HRP_MAX_WRITE_RECORDS)
        return 0;
    if (!VirtualQuery((LPCVOID)p, &mbi, sizeof(mbi)))
        return 0;
    if (mbi.State != MEM_COMMIT)
        return 0;
    if (mbi.Protect == 0 || mbi.Protect == PAGE_NOACCESS ||
        (mbi.Protect & PAGE_GUARD))
        return 0;
    if ((ULONG_PTR)mbi.BaseAddress + mbi.RegionSize < (ULONG_PTR)va + len)
        return 0;                                   /* 跨区域：不写 */
    if (memcmp(p, expect_old, len) != 0)
        return 0;                                   /* 写前复核原字节 */

    if (!VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &old_prot))
        return 0;
    rec = &set->rec[set->count];
    memcpy(rec->old_bytes, p, len);
    memcpy(p, data, len);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    ok = (memcmp(p, data, len) == 0);
    if (!VirtualProtect(p, len, old_prot, &tmp_prot))
        ok = 0;                                     /* 保护恢复失败也按失败处理 */
    if (!ok) {
        if (VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &tmp_prot)) {
            memcpy(p, expect_old, len);
            FlushInstructionCache(GetCurrentProcess(), p, len);
            VirtualProtect(p, len, old_prot, &tmp_prot);
        }
        return 0;
    }
    rec->va = va;
    rec->len = len;
    set->count++;
    return 1;
}

void hrp_rollback_all(HRP_WRITE_SET *set)
{
    int i;

    if (!set)
        return;
    for (i = set->count - 1; i >= 0; i--) {
        HRP_WRITE_RECORD *rec = &set->rec[i];
        unsigned char *p = (unsigned char *)(ULONG_PTR)rec->va;
        MEMORY_BASIC_INFORMATION mbi;
        DWORD old_prot = 0, tmp_prot = 0;

        if (!VirtualQuery((LPCVOID)p, &mbi, sizeof(mbi)))
            continue;
        if (!VirtualProtect(p, rec->len, PAGE_EXECUTE_READWRITE, &old_prot))
            continue;
        memcpy(p, rec->old_bytes, rec->len);
        FlushInstructionCache(GetCurrentProcess(), p, rec->len);
        VirtualProtect(p, rec->len,
                       (mbi.Protect == 0 || mbi.Protect == PAGE_NOACCESS)
                           ? PAGE_EXECUTE_READ : mbi.Protect,
                       &tmp_prot);
    }
    set->count = 0;
}
