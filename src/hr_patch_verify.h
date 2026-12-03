/* hr_patch_verify.h —— 目标镜像身份与补丁点预检（R22）
 *
 * 由 dinput8.dll 与 verify_test.exe 共用。只依赖 Windows 头文件，
 * 不写日志、不改文件；只读检查 + 受控内存写入（带原字节记录与回滚）。
 *
 * 受支持镜像（README/docs 登记的同一份）：
 *   NFS13_Remove_DRM.exe（游戏目录 NFS13.exe 与它逐字节相同）
 *   大小      13,672,448 B
 *   MD5       147821C97EF5A85A94892FF6F235C729
 *   SHA-256   380B9AFEBA7DC0AD5B238DD7EA428ACB6D079757FB8ED7868140C28F498F3877
 *   PE32 / i386 / ImageBase 0x400000 / SizeOfImage 0xDDD000
 */
#ifndef HR_PATCH_VERIFY_H
#define HR_PATCH_VERIFY_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HRP_SUPPORTED_FILE_SIZE 13672448u
#define HRP_IMAGE_BASE          0x00400000u
#define HRP_MAX_SECTIONS        16
#define HRP_MAX_WRITE_RECORDS   16
#define HRP_MAX_WRITE_BYTES     132

/* 站点运行时 VA（相对受支持镜像的固定布局，不是文件偏移） */
#define HRP_VA_HOOK             0x00840D00u  /* sub_840D00 入口 */
#define HRP_VA_HOOK_RETURN      0x00840D06u  /* 被搬走的 6 字节之后 */
#define HRP_HOOK_DISPLACED      6u           /* 81 EC 04 0C 00 00 */
#define HRP_VA_FIX1A            0x006C0EC8u
#define HRP_VA_FIX1B            0x006C0EDBu
#define HRP_VA_FIX2             0x00C68480u
#define HRP_VA_CAVE             0x00F81F00u  /* .text 尾部虚拟填充（加载时为 0） */
#define HRP_CAVE_LEN            101u         /* 0x65 */

/* 单人赛程清单（2026-11-29）——四处补丁，让线上大厅单人也能开 EASYDRIVE 赛程清单。
 *
 * 依据（全部经游戏内实测）：
 *   pl_menu    PlaylistManager::CanStartPlaylist 的 "人数<=1 就返回 false" 分支；
 *              UI 的 Locked 绑定直接取它的反值，所以这一处决定菜单能否点。
 *   pl_cancel  SoloPlayerCancelPlaylist 里的 CancelPlaylist(reason=1) 调用；
 *              不清掉就会弹「賽程清單已取消 / 沒有足夠的玩家」。
 *   pl_meet    集合点判定 `jl`（已到人数 < 应到人数就等）；跳过它直接走开赛分支。
 *   pl_count   玩家计数 `inc [esi+0xA6A0]` -> 直接置 2；6 字节放不下 10 字节的 mov，
 *              所以跳到一个新的代码洞（0xF81F80，同一片 .text 虚拟填充）。
 */
#define HRP_VA_PL_MENU          0x007126D9u
#define HRP_VA_PL_CANCEL        0x006764FEu
#define HRP_VA_PL_MEET          0x007606B9u
#define HRP_VA_PL_COUNT         0x006D125Cu
#define HRP_VA_PL_COUNT_RETURN  0x006D1262u  /* 被搬走的 6 字节之后 */
#define HRP_VA_PL_CAVE          0x00F81F80u  /* 与 HRP_VA_CAVE 同片，互不重叠 */
#define HRP_PL_CAVE_LEN         15u          /* mov(10) + jmp rel32(5) */

/* 线上同步 60 Hz（2026-11-30，SDK/VERSIONS/HAWAII_FINAL_PC/reports/线上同步速率-2026-11-29.md §40）
 *
 * 两处补丁配合，让"我的状态"每物理步投递给**所有**对端，而不再是每步只投一个。
 *
 * 依据（静态复原 + 2/3/4 人房实测，出向包率严格等于 60 × (对端数)）：
 *   sync_mask  0x589411  发射器 sub_5892D0 用 `mov edi,1 / shl di,cl` 生成 1<<槽位，
 *                        再 OR 进记录 +8 的"收件人掩码"（256 B 与 20 B 两条记录各一处）。
 *                        把 edi 直接置 0FFFh 并 NOP 掉移位后，两处掩码都变成全槽位。
 *                        收集器 sub_A87940 逐位测试该掩码，对每个存在的 peer 各投一份；
 *                        不存在的槽位由 `if (v7 >= 12) goto SKIP` 自动跳过。
 *   sync_excl  0x6ABC7B  选择器入参 a2（上次服务的槽位）恒置 -1，取消"同一槽位不得连续
 *                        被服务"的排除。这一步专治 2 人房：单活跃槽位时排除规则让选择器
 *                        隔步返回 -1，而记录只在返回有效槽位时构造 ⇒ 只有 30 Hz。
 *                        在掩码补丁之后它不再有害：投递由掩码决定，与选中哪个槽位无关
 *                        （实测 3/4 人房无人掉线、无独占）。
 */
#define HRP_VA_SYNC_MASK        0x00589411u
#define HRP_SYNC_MASK_LEN       8u
#define HRP_VA_SYNC_EXCL        0x006ABC7Bu
#define HRP_SYNC_EXCL_LEN       6u

#define HRP_STRUCT_SHA256_LEN   32

extern const unsigned char HRP_SUPPORTED_SHA256[HRP_STRUCT_SHA256_LEN];

typedef struct {
    char  name[9];
    DWORD va;
    DWORD vsize;
    DWORD raw_ptr;
    DWORD raw_size;
    DWORD flags;
} HRP_SECTION;

typedef struct {
    DWORD      file_size;
    WORD       pe_magic;
    WORD       machine;
    DWORD      image_base;
    DWORD      size_of_image;
    DWORD      size_of_headers;
    DWORD      entry_rva;
    WORD       section_count;
    HRP_SECTION sections[HRP_MAX_SECTIONS];
} HRP_IMAGE_FACTS;

/* 某个补丁点在进程内存里的状态 */
enum {
    HRP_SITE_ORIGINAL   = 0,  /* 原始字节：需要写入 */
    HRP_SITE_APPLIED    = 1,  /* 已是目标字节：跳过（幂等） */
    HRP_SITE_MISMATCH   = 2,  /* 既非原始也非目标：拒绝 */
    HRP_SITE_UNREADABLE = 3   /* 未提交/不可读：拒绝 */
};

/* 一个补丁点的定义；applied 为 NULL 表示"已应用形态"是动态生成的（照片挂钩） */
typedef struct {
    const char          *name;
    DWORD                va;
    const unsigned char *orig;
    DWORD                orig_len;
    const unsigned char *applied;
    DWORD                applied_len;
} HRP_SITE_SPEC;

enum {
    HRP_SITE_HOOK = 0,
    HRP_SITE_FIX1A,
    HRP_SITE_FIX1B,
    HRP_SITE_FIX2,
    HRP_SITE_CAVE,
    HRP_SITE_PL_MENU,
    HRP_SITE_PL_CANCEL,
    HRP_SITE_PL_MEET,
    HRP_SITE_PL_COUNT,
    HRP_SITE_PL_CAVE,
    HRP_SITE_SYNC_MASK,
    HRP_SITE_SYNC_EXCL,
    HRP_SITE_COUNT
};

extern const HRP_SITE_SPEC HRP_SITES[HRP_SITE_COUNT];

/* —— SHA-256（CryptoAPI） —— */
int hrp_sha256_buf(const void *data, size_t len, unsigned char out[HRP_STRUCT_SHA256_LEN]);
int hrp_sha256_file(const wchar_t *path, unsigned char out[HRP_STRUCT_SHA256_LEN],
                   char *why, UINT why_len);

/* —— 文件级预检 —— */
int hrp_parse_image_file(const wchar_t *path, HRP_IMAGE_FACTS *facts,
                        char *why, UINT why_len);
int hrp_image_rva_to_file(const HRP_IMAGE_FACTS *facts, DWORD rva,
                         DWORD *file_offset, int *file_backed);
int hrp_verify_site_bytes_file(const wchar_t *path, const HRP_IMAGE_FACTS *facts,
                              char *why, UINT why_len);
int hrp_verify_file_sha256(const wchar_t *path, char *why, UINT why_len);
/* 三段串联：结构 → 各站点原字节 → 整文件 SHA-256；任一失败即拒绝 */
int hrp_verify_image_file(const wchar_t *path, HRP_IMAGE_FACTS *facts,
                         char *why, UINT why_len);

/* —— 内存级预检与受控写入 —— */
int hrp_mem_site_state(const HRP_SITE_SPEC *site);

typedef struct {
    DWORD         va;
    DWORD         len;
    unsigned char old_bytes[HRP_MAX_WRITE_BYTES];
} HRP_WRITE_RECORD;

typedef struct {
    HRP_WRITE_RECORD rec[HRP_MAX_WRITE_RECORDS];
    int count;
} HRP_WRITE_SET;

/* 写入前比对 expect_old 与当前内存；成功后记录原字节。失败不改变内存。 */
int hrp_write_tracked(HRP_WRITE_SET *set, DWORD va,
                     const unsigned char *expect_old, const void *data, DWORD len);
/* 逆序恢复所有已记录写入，并把计数清零。 */
void hrp_rollback_all(HRP_WRITE_SET *set);

#ifdef __cplusplus
}
#endif
#endif /* HR_PATCH_VERIFY_H */
