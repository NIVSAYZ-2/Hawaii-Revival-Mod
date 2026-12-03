# Hawaii-Revival-Mod

**Need for Speed: Most Wanted (2012) 的客户端补丁包** —— 恢复被正式版删掉的拍照模式入口、修复拍照截图与上传、补上崩溃修复与单人赛程清单，并附带相机工具。

A client-side patch bundle for *Need for Speed: Most Wanted (2012)*: it restores the removed Photo Mode entry, fixes photo capture and upload, adds crash fixes and a solo race-list patch, and ships a camera toolkit.

> ⚠️ 本仓库包含**游戏资源文件**（`431082.BNDL`，见 §2），它归 Electronic Arts / Criterion 所有，不是本项目自制的代码。本仓库**不提供**游戏可执行文件，请使用你自己已购买的正版游戏。仅供个人使用，不得再分发或商用。

---

## 中文

### 1. 这是什么

正式版把开发版暂停菜单里的 **PHOTO MODE** 入口删掉了，而照片模式功能本身还在；同时游戏内置的 JPEG 编码链是**从未被调用过的死代码**，导致拍照后本地图片是 0 字节、上传请求体只有 multipart 头。

这两份文件分别解决：

| 文件 | 作用 |
| --- | --- |
| `dinput8.dll` | 进程内补丁：修复拍照导出与上传、两处崩溃修复、单人赛程清单、相机工具 |
| `431082.BNDL` | 暂停菜单包：把 **PHOTO MODE** 入口加回暂停菜单 |

> 游戏可执行文件不在本仓库内；补丁 DLL 要求游戏目录里的 `NFS13.exe` 是去 DRM 版（见 §2）。

### 2. 文件清单与哈希

| 文件 | 大小 | SHA-256 |
| --- | ---: | --- |
| `dinput8.dll` | 1,512,103 B | `4a49ceedeb12501950e0be5301e93ff5dab81b4f096bfbe5303cbdef65a1e30f` |
| `431082.BNDL` | 547,021 B | `36adb07a50d24c018a123bad443dfee3eb1eb0708248cf8ff28fde05c862d6df` |

- 本仓库**不包含游戏可执行文件**。补丁 DLL 要求游戏目录里的 `NFS13.exe` 是去 DRM 版：**13,672,448 B / SHA-256 `380b9afe…f3877`**（带壳的 `NFS13_Original.exe` 不适用）。请自行准备并核对大小与哈希。
- 网盘下载（`NFS13_Remove_DRM.exe`）：<https://pan.baidu.com/s/1P_iUGAgNk9A_F94Er2efgA?pwd=pdg2>，提取码 `pdg2`。下载后请核对大小与 SHA-256。
- `431082.BNDL` 的原版哈希是 `b9be5484…cb2dd1`；本文件是补丁后版本，455 个资源里只有暂停菜单屏对象（`idx=227`）不同，其余逐字节不变。

### 3. 安装

1. **备份游戏目录**（至少备份 `NFS13.exe` 与 `UI\SCREENS2\431082.BNDL`）；
2. 确认游戏目录里的 `NFS13.exe` 是去 DRM 版（13,672,448 B / `380b9afe…f3877`）；若不是，可从 §2 的网盘链接下载 `NFS13_Remove_DRM.exe` 并改名为 `NFS13.exe`；
3. 把 `dinput8.dll` 放到游戏目录，与 `NFS13.exe` 同级；
4. 把 `431082.BNDL` 覆盖到 `UI\SCREENS2\431082.BNDL`；
5. **完全退出并重启游戏**（暂停菜单包会被预加载）。

### 4. 各部分功能

#### 4.1 拍照模式：截图编码与上传（`dinput8.dll`）

- 游戏内置的 JPEG 编码链从未被调用，所以照片请求体只有 multipart 头、本地 `DreamShot\imageN.jpg` 是 0 字节；
- DLL 在进程内把截图编码成 JPEG、重建请求体，并落盘本地图片；
- 拍照后 `图片\Criterion Games\Need For Speed(TM) Most Wanted\DreamShot\` 里只新增 `imageN.png`（无损），游戏自己创建的 0 字节 `imageN.jpg` 占位会被删除；
- 上传给 Autolog 的请求体仍是三段 JPEG，格式未变。

#### 4.2 崩溃修复

在内存里复刻原 `FixCrash_V2` 的两处修复，**不改动游戏 exe 文件**。

#### 4.3 单人赛程清单

4 处补丁：线上大厅只有自己一人时，也能从 EASYDRIVE 启动「CRITERION／自訂賽程清單」。

#### 4.4 相机工具

- 全 HUD 隐藏；
- 追车跟随 / 看向；
- 相机轨迹（关键帧 + Catmull-Rom 播放）；
- `hr_camera.ini` 按键配置。

#### 4.5 暂停菜单 PHOTO MODE（`431082.BNDL`）

- 正式版删除的 **PHOTO MODE** 入口被加回暂停菜单；
- 离线驾驶按 ESC 的菜单变为：
  `CONTINUE → DRIVER DETAILS → MAP → MULTIPLAYER → PHOTO MODE → FRIENDS → SETTINGS → STORE → QUIT`；
- 原开发版还有 **PHOTOS**（照片画廊）入口，但画廊界面在本私服环境里会卡死（能列出条目但无法操作、客户端不发起取图），因此**默认不恢复**。

### 5. 版本预检与兼容性

`dinput8.dll` 启动时做三层**只读**预检，全部通过才写内存：

1. **身份**：主模块文件大小必须是 13,672,448 B，整文件 SHA-256 必须是 `380b9afe…f3877`；
2. **结构**：PE32 / i386 / ImageBase `0x400000`；12 个补丁点必须在可执行节内、不跨节，文件侧原字节与登记值一致；
3. **内存**：逐页确认补丁点已提交且可读，只接受「原始字节」或「本补丁已应用」两种状态。

任何一步不通过就**什么都不写**（表现为补丁不生效），不会留下写了一半的状态。写入时每点都做 `VirtualProtect` → 写 → 恢复保护 → `FlushInstructionCache` → 回读比对，失败按逆序回滚。

要求：Windows 7+、32 位游戏、游戏 exe 为去 DRM 版（带壳的 `NFS13_Original.exe` 不适用）。

### 6. 回滚

- 删除游戏目录里的 `dinput8.dll`；
- 恢复备份的 `NFS13.exe`；
- 恢复备份的 `UI\SCREENS2\431082.BNDL`；
- 重启游戏。

### 7. 已知限制

- 只对本体离线 / 私服有意义，换官方服务器时行为未验证；
- 补丁 DLL **完全静默**，不写日志，排错只能靠行为判断；
- 照片模式入口与拍照修复**互不冲突**，建议一起装：一个恢复入口，一个修复拍照上传；
- 相机工具的具体按键见 `hr_camera.ini`（随 DLL 生成或附带）。

### 8. 源码与构建

`dinput8.dll` 的完整源码在本仓库 `src/` 下。**源码公开仅为可读性与研究参考，不授予任何使用、修改或分发许可**（见 §9）。

```text
src/
├─ hr_patch_dll.c          DLL 入口、dinput8 代理导出、补丁安装
├─ hr_patch_verify.c/.h    身份与补丁点校验
├─ hr_overlay.cpp          ImGui 覆盖层
├─ hr_camera.cpp/.h        相机工具
├─ dinput8.def             导出表（dinput8 代理）
├─ build.ps1               构建脚本
├─ proxy_test.c / verify_test.c   校验工具源码
└─ third_party/imgui/      ImGui（MIT，自带 LICENSE.txt）
```

构建要求：Windows + **32 位 MinGW-w64**（`i686-w64-mingw32-gcc/g++`）。把工具链加入 `PATH`，或设置环境变量 `HR_TOOLS_DIR` 指向其安装目录。

```powershell
powershell -ExecutionPolicy Bypass -File src\build.ps1
```

产物为 `src\dinput8.dll`。**不保证**与仓库根目录那份发布 DLL 逐字节一致：不同工具链版本会产生不同字节，功能相同；发布版对应的大小与哈希见 §2。

### 9. 版权与免责声明

- `431082.BNDL` 是**游戏资源的修改版本**，著作权归 Electronic Arts / Criterion 所有；本仓库不对其主张任何权利。
- 本项目仅提供补丁与说明，供**已购买正版游戏**的玩家在个人环境中使用。
- **不得**用于商业用途，**不得**再分发本仓库中的游戏文件。
- 使用本补丁可能违反游戏服务条款，作者不对账号、存档或系统损失承担责任。
- 名称、文档与代码的解释权归作者所有。

---

## English

### 1. What this is

The retail release removed the **PHOTO MODE** entry from the pause menu (the feature itself is still there), and the game's built-in JPEG encoder is **dead code that is never called** — so local photos end up as 0-byte placeholders and the upload body contains only multipart headers.

This bundle contains two files:

| File | Purpose |
| --- | --- |
| `dinput8.dll` | In-process patch: photo export/upload fix, two crash fixes, solo race list, camera toolkit |
| `431082.BNDL` | Pause-menu package: restores the **PHOTO MODE** entry |

> The game executable is **not** included; the patch DLL requires the DRM-free `NFS13.exe` in the game directory (see §2).

### 2. Files and hashes

| File | Size | SHA-256 |
| --- | ---: | --- |
| `dinput8.dll` | 1,512,103 B | `4a49ceedeb12501950e0be5301e93ff5dab81b4f096bfbe5303cbdef65a1e30f` |
| `431082.BNDL` | 547,021 B | `36adb07a50d24c018a123bad443dfee3eb1eb0708248cf8ff28fde05c862d6df` |

The game executable is **not** included. The patch DLL requires the DRM-free `NFS13.exe` in the game directory: **13,672,448 B / SHA-256 `380b9afe…f3877`** (the packed `NFS13_Original.exe` is not supported). Prepare and verify it yourself.

- Cloud download (`NFS13_Remove_DRM.exe`): <https://pan.baidu.com/s/1P_iUGAgNk9A_F94Er2efgA?pwd=pdg2>, extraction code `pdg2`. Verify size and SHA-256 after downloading.

### 3. Installation

1. **Back up the game directory** (at minimum `NFS13.exe` and `UI\SCREENS2\431082.BNDL`);
2. make sure `NFS13.exe` in the game directory is the DRM-free build (13,672,448 B / `380b9afe…f3877`); if not, download `NFS13_Remove_DRM.exe` from the link in §2 and rename it to `NFS13.exe`;
3. put `dinput8.dll` next to `NFS13.exe`;
4. overwrite `UI\SCREENS2\431082.BNDL`;
5. **fully exit and restart the game** (the pause-menu package is preloaded).

### 4. Features

**Photo capture and upload (`dinput8.dll`)**

- The built-in JPEG encoder is never invoked, so upload bodies contain only multipart headers and local `DreamShot\imageN.jpg` files are 0 bytes;
- the DLL encodes the screenshot to JPEG in-process, rebuilds the request body and writes a local image;
- after a photo, only `imageN.png` (lossless) is added under the game's `DreamShot\` folder; the 0-byte `imageN.jpg` placeholder is removed;
- the uploaded body is still three JPEG segments — the wire format is unchanged.

**Crash fixes** — two fixes from `FixCrash_V2` are recreated in memory; the game executable is not modified.

**Solo race list** — four patches let a lone player start 「CRITERION／自訂賽程清單」 from EASYDRIVE in the online lobby.

**Camera toolkit** — full HUD hiding, chase follow/look-at, camera paths (keyframes + Catmull-Rom playback) and `hr_camera.ini` key bindings.

**Pause-menu PHOTO MODE (`431082.BNDL`)** — restores the entry so the ESC menu reads
`CONTINUE → DRIVER DETAILS → MAP → MULTIPLAYER → PHOTO MODE → FRIENDS → SETTINGS → STORE → QUIT`.
The development build's **PHOTOS** gallery entry is intentionally **not** restored: in this environment the gallery lists entries but becomes unresponsive and never requests images.

### 5. Version pre-check and compatibility

`dinput8.dll` performs three read-only checks before writing anything:

1. **Identity** — main module must be 13,672,448 B with SHA-256 `380b9afe…f3877`;
2. **Structure** — PE32 / i386 / ImageBase `0x400000`; all 12 patch sites must lie within executable sections without crossing boundaries, with registered original bytes;
3. **Memory** — each site must be committed and readable, in either the original or already-patched state.

If any check fails nothing is written (the patch simply does not apply). Writes use `VirtualProtect` → write → restore protection → `FlushInstructionCache` → read-back, rolling back in reverse order on failure.

Requires Windows 7+, a 32-bit game build and the DRM-free executable (the packed `NFS13_Original.exe` is not supported).

### 6. Uninstall

Delete `dinput8.dll` from the game directory, restore the backed-up `NFS13.exe` and `UI\SCREENS2\431082.BNDL`, then restart the game.

### 7. Known limitations

- Only meaningful for offline / private-server play; behaviour against official servers is unverified;
- the patch DLL is completely silent — no logs, diagnose by behaviour only;
- the photo-mode entry and the photo fix are independent — install both;
- camera key bindings live in `hr_camera.ini`.

### 8. Source and build

The complete source of `dinput8.dll` lives under `src/`. **The source is published for readability and research reference only; no permission to use, modify or redistribute it is granted** (see §9).

```text
src/
├─ hr_patch_dll.c         DLL entry, dinput8 proxy exports, patch installation
├─ hr_patch_verify.c/.h   identity and patch-site verification
├─ hr_overlay.cpp         ImGui overlay
├─ hr_camera.cpp/.h       camera toolkit
├─ dinput8.def            export table (dinput8 proxy)
├─ build.ps1              build script
├─ proxy_test.c / verify_test.c   verification tool sources
└─ third_party/imgui/     ImGui (MIT, ships its LICENSE.txt)
```

Requirements: Windows and a **32-bit MinGW-w64** toolchain (`i686-w64-mingw32-gcc/g++`). Put it on `PATH` or point `HR_TOOLS_DIR` at its installation root.

```powershell
powershell -ExecutionPolicy Bypass -File src\build.ps1
```

The output is `src\dinput8.dll`. It is **not** guaranteed to be byte-identical to the released DLL in the repository root: different toolchain versions produce different bytes with the same behaviour; see §2 for the released size and hash.

### 9. Copyright and disclaimer

- `431082.BNDL` is a **modified version of the game assets**; copyright belongs to Electronic Arts / Criterion. This project claims no rights over it.
- The bundle is provided for players who **own the game**, for personal use only.
- **No** commercial use and **no** redistribution of the game files in this repository.
- Using these patches may violate the game's terms of service; the author is not liable for account, save or system damage.
- Interpretation of the name, documentation and code belongs to the author.
