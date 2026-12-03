/* verify_test.c —— R22 预检 / 写入 / 回滚自检程序（开发用，不随游戏分发）
 *
 * 用途：在不必启动游戏的前提下，证明 hr_patch_verify.c 的三类行为：
 *   1) 受支持镜像：结构、各站点原字节、整文件 SHA-256 全部通过；
 *   2) 明确不支持的镜像（改字节/改 PE 字段/截断/追加）：在**任何写入前**拒绝；
 *   3) 内存写入：写前复核、写后回读、失败回滚（含"已写一半再失败"）。
 *
 * 构建（32 位，且不能占用 0x400000，否则无法把游戏镜像映射到首选基址）：
 *   i686-w64-mingw32-gcc -O2 -Wall -Wextra -o verify_test.exe \
 *       verify_test.c hr_patch_verify.c "-Wl,--image-base=0x02000000"
 *
 * 输出为纯 ASCII，避免控制台代码页差异；退出码 0 = 全部符合预期。
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hr_patch_verify.h"

#define DEFAULT_IMAGE L"G:\\Need For Speed\\Need for Speed(TM) Most Wanted\\NFS13.exe"

static int g_failed;

static void check(const char *label, int ok)
{
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok)
        g_failed = 1;
}

static void print_hex(const unsigned char *buf, DWORD len)
{
    DWORD i;
    for (i = 0; i < len; i++)
        printf("%02X", buf[i]);
}

/* ------------------------------------------------------------------ */
/* 临时文件                                                            */
/* ------------------------------------------------------------------ */
static int make_temp_copy(const wchar_t *src, wchar_t *out, DWORD out_len)
{
    wchar_t dir[MAX_PATH];
    wchar_t name[MAX_PATH];

    if (!GetTempPathW(MAX_PATH, dir))
        return 0;
    if (!GetTempFileNameW(dir, L"dsv", 0, name))
        return 0;
    if (!CopyFileW(src, name, FALSE)) {
        DeleteFileW(name);
        return 0;
    }
    if (wcslen(name) + 1 > out_len)
        return 0;
    wcscpy(out, name);
    return 1;
}

static int set_file_byte(const wchar_t *path, DWORD offset, unsigned char value)
{
    HANDLE h;
    LARGE_INTEGER li;
    DWORD wrote = 0;
    BOOL ok;

    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN)) {
        CloseHandle(h);
        return 0;
    }
    ok = WriteFile(h, &value, 1, &wrote, NULL) && wrote == 1;
    CloseHandle(h);
    return ok;
}

static int set_file_word(const wchar_t *path, DWORD offset, unsigned short value)
{
    HANDLE h;
    LARGE_INTEGER li;
    DWORD wrote = 0;
    BOOL ok;

    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN)) {
        CloseHandle(h);
        return 0;
    }
    ok = WriteFile(h, &value, 2, &wrote, NULL) && wrote == 2;
    CloseHandle(h);
    return ok;
}

static int truncate_file(const wchar_t *path, DWORD size)
{
    HANDLE h;
    LARGE_INTEGER li;
    BOOL ok;

    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    li.QuadPart = (LONGLONG)size;
    ok = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    return ok;
}

static int append_file_bytes(const wchar_t *path, const void *data, DWORD len)
{
    HANDLE h;
    LARGE_INTEGER zero;
    DWORD wrote = 0;
    BOOL ok;

    h = CreateFileW(path, FILE_APPEND_DATA, 0, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    zero.QuadPart = 0;
    SetFilePointerEx(h, zero, NULL, FILE_END);
    ok = WriteFile(h, data, len, &wrote, NULL) && wrote == len;
    CloseHandle(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 1) SHA-256 向量                                                     */
/* ------------------------------------------------------------------ */
static int hex_equals(const unsigned char *digest, const char *hex)
{
    char buf[65];
    DWORD i;
    for (i = 0; i < HRP_STRUCT_SHA256_LEN; i++)
        sprintf(buf + i * 2, "%02x", digest[i]);
    buf[64] = 0;
    return strcmp(buf, hex) == 0;
}

static void test_sha_vectors(void)
{
    unsigned char digest[HRP_STRUCT_SHA256_LEN];

    printf("[1] SHA-256 known-answer tests\n");
    memset(digest, 0, sizeof(digest));
    check("sha256('abc')",
          hrp_sha256_buf("abc", 3, digest) &&
          hex_equals(digest, "ba7816bf8f01cfea414140de5dae2223"
                             "b00361a396177a9cb410ff61f20015ad"));
    memset(digest, 0, sizeof(digest));
    check("sha256('')",
          hrp_sha256_buf("", 0, digest) &&
          hex_equals(digest, "e3b0c44298fc1c149afbf4c8996fb9242"
                             "7ae41e4649b934ca495991b7852b855"));
}

/* ------------------------------------------------------------------ */
/* 2) 受支持镜像                                                       */
/* ------------------------------------------------------------------ */
static void test_supported_image(const wchar_t *path)
{
    HRP_IMAGE_FACTS facts;
    char why[192];
    unsigned char digest[HRP_STRUCT_SHA256_LEN];

    printf("[2] supported image: %ls\n", path);
    check("parse PE structure",
          hrp_parse_image_file(path, &facts, why, sizeof(why)));
    if (facts.file_size != HRP_SUPPORTED_FILE_SIZE)
        check("file size is the supported one", 0);
    else
        check("file size is the supported one", 1);
    check("PE32 / i386 / ImageBase 0x400000",
          facts.pe_magic == 0x10B && facts.machine == 0x14C &&
          facts.image_base == HRP_IMAGE_BASE);
    check("all patch sites resolve to executable sections with original bytes",
          hrp_verify_site_bytes_file(path, &facts, why, sizeof(why)));
    if (!hrp_verify_site_bytes_file(path, &facts, why, sizeof(why)))
        printf("      why: %s\n", why);
    check("whole-file SHA-256 matches",
          hrp_verify_file_sha256(path, why, sizeof(why)));
    if (!hrp_verify_file_sha256(path, why, sizeof(why)))
        printf("      why: %s\n", why);
    check("combined verification passes",
          hrp_verify_image_file(path, &facts, why, sizeof(why)));
    if (!hrp_verify_image_file(path, &facts, why, sizeof(why)))
        printf("      why: %s\n", why);
    if (hrp_sha256_file(path, digest, why, sizeof(why))) {
        printf("      sha256: ");
        print_hex(digest, HRP_STRUCT_SHA256_LEN);
        printf("\n");
    }
}

/* ------------------------------------------------------------------ */
/* 3) 负例：不支持的镜像必须在写入前被拒绝                             */
/* ------------------------------------------------------------------ */
static void test_negatives(const wchar_t *path)
{
    HRP_IMAGE_FACTS facts;
    char why[192];
    wchar_t tmp[MAX_PATH];
    unsigned char zero5[5] = { 0 };

    printf("[3] negative images (must be refused before any write)\n");
    check("baseline parse ok", hrp_parse_image_file(path, &facts, why, sizeof(why)));

    /* 3a) 改 .text 中与补丁无关的一个字节：结构/站点仍过，SHA-256 必挂 */
    if (make_temp_copy(path, tmp, MAX_PATH) &&
        set_file_byte(tmp, 0x2000, 0x90)) {
        check("3a unrelated byte flip: structure still parses",
              hrp_parse_image_file(tmp, &facts, why, sizeof(why)));
        check("3a unrelated byte flip: site bytes still match",
              hrp_verify_site_bytes_file(tmp, &facts, why, sizeof(why)));
        check("3a unrelated byte flip: SHA-256 rejects",
              !hrp_verify_file_sha256(tmp, why, sizeof(why)));
        check("3a unrelated byte flip: combined rejects",
              !hrp_verify_image_file(tmp, &facts, why, sizeof(why)));
        DeleteFileW(tmp);
    } else {
        check("3a fixture creation", 0);
    }

    /* 3b) 改 FIX1A 站点原字节：站点级必须拒绝 */
    if (make_temp_copy(path, tmp, MAX_PATH)) {
        DWORD off = 0;
        int backed = 0;
        HRP_IMAGE_FACTS clean;
        hrp_parse_image_file(path, &clean, why, sizeof(why));
        if (hrp_image_rva_to_file(&clean, HRP_VA_FIX1A - HRP_IMAGE_BASE, &off, &backed) &&
            backed && set_file_byte(tmp, off, 0x00)) {
            check("3b patch-site byte flip: structure still parses",
                  hrp_parse_image_file(tmp, &facts, why, sizeof(why)));
            check("3b patch-site byte flip: site bytes reject",
                  !hrp_verify_site_bytes_file(tmp, &facts, why, sizeof(why)));
            check("3b patch-site byte flip: combined rejects",
                  !hrp_verify_image_file(tmp, &facts, why, sizeof(why)));
        } else {
            check("3b fixture creation", 0);
        }
        DeleteFileW(tmp);
    } else {
        check("3b fixture creation", 0);
    }

    /* 3c) 破坏 PE 签名 */
    if (make_temp_copy(path, tmp, MAX_PATH)) {
        DWORD e_lfanew = 0;
        HANDLE h = CreateFileW(tmp, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD got = 0;
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER li;
            li.QuadPart = 0x3C;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN);
            ReadFile(h, &e_lfanew, 4, &got, NULL);
            CloseHandle(h);
        }
        if (set_file_byte(tmp, e_lfanew, 0x00)) {
            check("3c broken PE signature: structure rejects",
                  !hrp_parse_image_file(tmp, &facts, why, sizeof(why)));
            check("3c broken PE signature: combined rejects",
                  !hrp_verify_image_file(tmp, &facts, why, sizeof(why)));
        } else {
            check("3c fixture creation", 0);
        }
        DeleteFileW(tmp);
    }

    /* 3d) 把 machine 改成 amd64 */
    if (make_temp_copy(path, tmp, MAX_PATH)) {
        DWORD e_lfanew = 0;
        HANDLE h = CreateFileW(tmp, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD got = 0;
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER li;
            li.QuadPart = 0x3C;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN);
            ReadFile(h, &e_lfanew, 4, &got, NULL);
            CloseHandle(h);
        }
        if (set_file_word(tmp, e_lfanew + 4, 0x8664)) {
            check("3d machine=amd64: structure rejects",
                  !hrp_parse_image_file(tmp, &facts, why, sizeof(why)));
        } else {
            check("3d fixture creation", 0);
        }
        DeleteFileW(tmp);
    }

    /* 3e) 改 ImageBase */
    if (make_temp_copy(path, tmp, MAX_PATH)) {
        DWORD e_lfanew = 0;
        HANDLE h = CreateFileW(tmp, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD got = 0;
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER li;
            li.QuadPart = 0x3C;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN);
            ReadFile(h, &e_lfanew, 4, &got, NULL);
            CloseHandle(h);
        }
        if (set_file_word(tmp, e_lfanew + 24 + 28, 0x0020)) {
            check("3e image base changed: structure rejects",
                  !hrp_parse_image_file(tmp, &facts, why, sizeof(why)));
        } else {
            check("3e fixture creation", 0);
        }
        DeleteFileW(tmp);
    }

    /* 3f) 截断 */
    if (make_temp_copy(path, tmp, MAX_PATH)) {
        if (truncate_file(tmp, 0x800)) {
            check("3f truncated image: structure rejects",
                  !hrp_parse_image_file(tmp, &facts, why, sizeof(why)));
            check("3f truncated image: combined rejects",
                  !hrp_verify_image_file(tmp, &facts, why, sizeof(why)));
        } else {
            check("3f fixture creation", 0);
        }
        DeleteFileW(tmp);
    }

    /* 3g) 追加 1 字节：大小不符 */
    if (make_temp_copy(path, tmp, MAX_PATH)) {
        if (append_file_bytes(tmp, zero5, 1)) {
            check("3g appended byte: identity rejects",
                  !hrp_verify_file_sha256(tmp, why, sizeof(why)));
            check("3g appended byte: combined rejects",
                  !hrp_verify_image_file(tmp, &facts, why, sizeof(why)));
        } else {
            check("3g fixture creation", 0);
        }
        DeleteFileW(tmp);
    }

    /* 3h) 不存在的文件 */
    check("3h missing file: combined rejects",
          !hrp_verify_image_file(L"Z:\\dsv-does-not-exist.exe", &facts,
                                why, sizeof(why)));
}

/* ------------------------------------------------------------------ */
/* 4) 内存布局：状态判定、写入、回滚、部分失败                         */
/* ------------------------------------------------------------------ */
/* 按真实节布局把镜像铺进一块新内存（不要求 0x400000：32 位进程堆会占用
 * 0xBC0000 以上，整块 14 MB 镜像无法映射回首选基址）。返回映像首地址。 */
static unsigned char *map_image_anywhere(const wchar_t *path,
                                         const HRP_IMAGE_FACTS *facts)
{
    HANDLE h;
    unsigned char *raw;
    unsigned char *view;
    DWORD got = 0;
    int i;

    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    raw = (unsigned char *)malloc(facts->file_size);
    if (!raw) {
        CloseHandle(h);
        return NULL;
    }
    if (!ReadFile(h, raw, facts->file_size, &got, NULL) || got != facts->file_size) {
        free(raw);
        CloseHandle(h);
        return NULL;
    }
    CloseHandle(h);

    view = (unsigned char *)VirtualAlloc(NULL, facts->size_of_image,
                                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!view) {
        free(raw);
        return NULL;
    }
    for (i = 0; i < (int)facts->section_count; i++) {
        const HRP_SECTION *s = &facts->sections[i];
        DWORD copy = s->raw_size < s->vsize ? s->raw_size : s->vsize;
        if (copy)
            memcpy(view + s->va, raw + s->raw_ptr, copy);
    }
    /* 头部也照原样铺上（预检不读内存头，但保持布局真实） */
    memcpy(view, raw, facts->size_of_headers);

    for (i = 0; i < (int)facts->section_count; i++) {
        const HRP_SECTION *s = &facts->sections[i];
        DWORD prot = PAGE_READWRITE;
        if (s->flags & IMAGE_SCN_MEM_EXECUTE)
            prot = (s->flags & IMAGE_SCN_MEM_WRITE) ? PAGE_EXECUTE_READWRITE
                                                    : PAGE_EXECUTE_READ;
        else if (!(s->flags & IMAGE_SCN_MEM_WRITE))
            prot = PAGE_READONLY;
        VirtualProtect(view + s->va, s->vsize, prot, &got);
    }
    free(raw);
    return view;
}

static void test_memory(const wchar_t *path)
{
    HRP_IMAGE_FACTS facts;
    char why[192];
    unsigned char *view;
    DWORD base;
    HRP_SITE_SPEC sites[HRP_SITE_COUNT];
    HRP_WRITE_SET set;
    unsigned char zero5[5] = { 0 };
    unsigned char *fix1a;
    unsigned char *hook;
    HRP_SITE_SPEC bad;
    int i;

    printf("[4] in-memory precheck / write / rollback\n");
    if (!hrp_parse_image_file(path, &facts, why, sizeof(why))) {
        check("4: parse supported image for mapping", 0);
        return;
    }
    view = map_image_anywhere(path, &facts);
    check("image-sized test buffer allocated", view != NULL);
    if (!view) {
        printf("      mapping failed, err=%lu\n", (unsigned long)GetLastError());
        return;
    }
    base = (DWORD)(ULONG_PTR)view;
    printf("      test base=0x%08lX (real 0x%08lX; sites shifted by %ld)\n",
           (unsigned long)base, (unsigned long)HRP_IMAGE_BASE,
           (long)((int)base - (int)HRP_IMAGE_BASE));

    /* 站点表整体平移到测试基址：这里只验证内存侧逻辑；
     * 真实 VA 常量本身已由文件级 RVA→节/字节校验覆盖。 */
    for (i = 0; i < HRP_SITE_COUNT; i++) {
        sites[i] = HRP_SITES[i];
        sites[i].va = (DWORD)(base + (HRP_SITES[i].va - HRP_IMAGE_BASE));
    }
    fix1a = view + (HRP_VA_FIX1A - HRP_IMAGE_BASE);
    hook = view + (HRP_VA_HOOK - HRP_IMAGE_BASE);

    for (i = 0; i < HRP_SITE_COUNT; i++)
        check(sites[i].name, hrp_mem_site_state(&sites[i]) == HRP_SITE_ORIGINAL);
    check("hook entry holds original bytes",
          memcmp(hook, sites[HRP_SITE_HOOK].orig, HRP_HOOK_DISPLACED) == 0);

    /* 4a) 正常写入：写前复核 + 写后回读 */
    set.count = 0;
    check("write FIX1A with correct expectation",
          hrp_write_tracked(&set, sites[HRP_SITE_FIX1A].va,
                           sites[HRP_SITE_FIX1A].orig,
                           sites[HRP_SITE_FIX1A].applied, 5));
    check("memory holds applied bytes",
          memcmp(fix1a, sites[HRP_SITE_FIX1A].applied, 5) == 0);
    check("site state reports APPLIED after write",
          hrp_mem_site_state(&sites[HRP_SITE_FIX1A]) == HRP_SITE_APPLIED);

    /* 4b) 过期期望值：必须拒绝（防止覆盖别人刚写的字节） */
    check("stale expectation is refused",
          !hrp_write_tracked(&set, sites[HRP_SITE_FIX1A].va,
                            sites[HRP_SITE_FIX1A].orig,
                            sites[HRP_SITE_FIX1A].applied, 5));
    check("refused write did not change memory",
          memcmp(fix1a, sites[HRP_SITE_FIX1A].applied, 5) == 0);

    /* 4c) 不可读地址：必须拒绝 */
    check("write to unmapped address is refused",
          !hrp_write_tracked(&set, 0x00000010, zero5, zero5, 5));

    /* 4d) 回滚：已写点恢复原字节 */
    hrp_rollback_all(&set);
    check("rollback restored original bytes",
          memcmp(fix1a, sites[HRP_SITE_FIX1A].orig, 5) == 0);
    check("site state reports ORIGINAL after rollback",
          hrp_mem_site_state(&sites[HRP_SITE_FIX1A]) == HRP_SITE_ORIGINAL);
    check("rollback cleared the write set", set.count == 0);

    /* 4e) 连续两点写入后整体回滚（模拟"写入中途失败"的实际恢复路径） */
    set.count = 0;
    check("write CAVE", hrp_write_tracked(&set, sites[HRP_SITE_CAVE].va,
                                        sites[HRP_SITE_CAVE].orig,
                                        sites[HRP_SITE_CAVE].applied,
                                        HRP_CAVE_LEN));
    check("write FIX2", hrp_write_tracked(&set, sites[HRP_SITE_FIX2].va,
                                        sites[HRP_SITE_FIX2].orig,
                                        sites[HRP_SITE_FIX2].applied, 7));
    check("third write (unmapped) fails", !hrp_write_tracked(&set, 0x00000010,
                                                            zero5, zero5, 5));
    hrp_rollback_all(&set);
    check("CAVE restored",
          memcmp(view + (HRP_VA_CAVE - HRP_IMAGE_BASE),
                 sites[HRP_SITE_CAVE].orig, HRP_CAVE_LEN) == 0);
    check("FIX2 restored",
          memcmp(view + (HRP_VA_FIX2 - HRP_IMAGE_BASE),
                 sites[HRP_SITE_FIX2].orig, 7) == 0);

    /* 4f) 不可读站点判定 */
    memset(&bad, 0, sizeof(bad));
    bad.name = "bad";
    bad.va = 0x10;
    bad.orig = zero5;
    bad.orig_len = 5;
    check("unmapped site reports UNREADABLE",
          hrp_mem_site_state(&bad) == HRP_SITE_UNREADABLE);

    VirtualFree(view, 0, MEM_RELEASE);
}

int main(int argc, char **argv)
{
    wchar_t image[MAX_PATH] = DEFAULT_IMAGE;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1) {
        if (!MultiByteToWideChar(CP_ACP, 0, argv[1], -1, image, MAX_PATH)) {
            printf("bad image path argument\n");
            return 2;
        }
    }
    printf("hr_patch verify_test (R22)\n");
    test_sha_vectors();
    test_supported_image(image);
    test_negatives(image);
    test_memory(image);
    printf("\n%s (%d failure%s)\n", g_failed ? "FAILED" : "OK",
           g_failed, g_failed == 1 ? "" : "s");
    return g_failed ? 1 : 0;
}
