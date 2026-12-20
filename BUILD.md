# TranslateNX 编译 / 部署速查（务必先看这里）

> 用户要求：把编译环境固定记录下来，不要再每次重新找工具链、重复踩同样的坑。
> 本文件是**唯一权威的构建说明**；`.workbuddy/memory/MEMORY.md` 里也放了精简版。
> `ocr_api=moe`（手机 MoeTranslate 局域网 OCR/翻译）的配置见 `MOE_SETUP.md`。

## 1. 唯一正确的编译命令

```bash
export PATH="/d/Program_Files/mysys2/opt/devkitpro/devkitA64/bin:/d/Program_Files/mysys2/usr/bin:$PATH"
cd "E:/Project/TranslateNX/overlay"
make -j4 DEVKITPRO="D:/Program_Files/mysys2/opt/devkitpro"
```

或者直接用一键脚本（推荐，等价、自动校验产物）：

```bash
bash "E:/Project/TranslateNX/build.sh"
```

产物：`E:/Project/TranslateNX/overlay/translatenx.ovl`（同步生成 `.elf` / `.nacp`，`.elf` 用于符号化崩溃栈）。

## 2. 环境事实（不要猜）

| 项 | 值 |
| --- | --- |
| 完整 devkitPro | `D:/Program_Files/mysys2/opt/devkitpro` |
| 编译器 / addr2line / nm | `/d/Program_Files/mysys2/opt/devkitpro/devkitA64/bin/`（`aarch64-none-elf-g++`、`aarch64-none-elf-addr2line`、`aarch64-none-elf-gcc-nm` 都在这里） |
| 正确的 make | `/d/Program_Files/mysys2/usr/bin/make.exe`（MSYS2 make） |
| libnx | 4.12.0-1（pacman 源已是最新，与 nx-ovlloader 2.0.4 一致） |
| C++ 标准 | `-std=c++20`（Makefile 内已设） |
| 版本 | `APP_VERSION := 1.5.2`（`overlay/Makefile`） |

**坑 1（最常犯）**：项目里的 `E:/Project/TranslateNX/devkitpro/` 是**空壳**——`devkitA64/bin/` 为空、缺 `devkitA64/base_rules`。设 `DEVKITPRO=/e/Project/TranslateNX/devkitpro` 会报 `devkitA64/base_rules: No such file or directory`。日志 2026-12-20 曾误记为"项目自带就是编译环境"，**已更正，不要用**。

**坑 2**：Git Bash 里直接 `make` 会命中 `mingw32-make`，不能正确处理 devkitPro 的 `switch_rules` / `base_rules`。必须把 `/d/Program_Files/mysys2/usr/bin` 放在 PATH 前面用 MSYS2 make。

**坑 3**：`export DEVKITPRO=...` 后再 `make` 曾出现 Makefile 读不到变量（报 `Please set DEVKITPRO`）。**用命令行参数 `make -j4 DEVKITPRO="D:/Program_Files/mysys2/opt/devkitpro"`**，稳定可用。

**坑 4**：不要把 PATH 里只加 `devkitA64/bin` 就以为够了，会 `make: command not found`（Git Bash 无 make）；两个目录都要加。

**坑 5**：libnx 没有 `svcYield`（编译报未声明）。让出时间片用 `svcSleepThread(0)`。

**坑 6**：崩溃符号化别再手写 Python ELF/NRO 解析器（`debug/elfsym.py`、`debug/nrosym.py` 是当时的权宜之计）。直接用 `aarch64-none-elf-addr2line -e overlay/translatenx.elf -f -C <offset>`；注意 .elf 必须与卡上 .ovl 同版本，否则偏移对不上。

## 3. 上传到 Switch

### FTP（优先，脚本已封装中文路径转义）
```
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "E:/Project/TranslateNX/deploy_ftp.ps1"
```
- 脚本内 IP 为 `192.168.1.6:21`；**实际常用 IP 是 `192.168.1.7`**（.6 已多次不可达），连不上先改脚本里的 `$ip`。
- 上传目标 `/1. SD卡:/switch/.overlays/translate.ovl`，脚本会回读大小校验，结果看 `deploy_log.txt`。
- 上传完务必比对 `sha256sum overlay/translatenx.ovl` 与卡上文件，确认版本一致再让用户测试。

### hekate UMS / 读卡器（FTP 挂了就用这个）
1. 扫描挂载：`Get-Partition | Where-Object { $_.DriveType -eq 'Removable' }`。
2. 出现 SD 分区但**无盘符**就直接自动分配，不用问用户：
   `Add-PartitionAccessPath -DiskNumber N -PartitionNumber M -AssignDriveLetter`（**只给 SD 的 FAT 分区，别给 EFI 分区**，曾误分配过）。
3. 读写 `/switch/.overlays/translate.ovl`、`/atmosphere/crash_reports/`、`/atmosphere/fatal_reports/`、`/switch/TranslateNX_diag.txt`。
4. **处理完自动弹出**：`mountvol <盘符>: /p`。这是用户明确要求的固定流程。

## 4. 其他固定规则
- 下载新依赖/工具时走 Clash 代理（verge-mihomo `127.0.0.1:7897`）；本地编译不需要代理。
- `git push` 默认直连 GitHub 会 `Recv failure: Connection was reset`，**走 Clash 代理**：`git -c http.proxy=http://127.0.0.1:7897 -c https.proxy=http://127.0.0.1:7897 push origin main`（2026-12-20 17:35 已验证成功）。仅当代理本身干扰时才用 `-c http.proxy= -c https.proxy=` 绕过。
- 崩溃报告目录：`/atmosphere/crash_reports/`（栈）、`/atmosphere/fatal_reports/`（fatal code）；诊断日志 `/switch/TranslateNX_diag.txt`。
- 用户偏好：不要反复问调试细节，直接扫描/分配/读取/弹出，一次做完。

## 5. 自动 Release（GitHub Actions）
- `.github/workflows/release.yml`：**每次 push 到 main** 自动在 `devkitpro/devkita64` 容器里编译，并把产物更新到 `v<APP_VERSION>` 的 Release（资产 `translate.ovl` + `TranslateNX-v<版本>.zip`），无需手动上传。
- 版本号来自 `overlay/Makefile` 的 `APP_VERSION`；升版本会生成新 tag，不升则更新同一个 Release（`softprops/action-gh-release@v2` 的 `overwrite_files: true`，**没有** `update_existing` 这个输入，别再写错）。
- Release 地址：`https://github.com/Ghoooooostie/TranslateNX/releases/tag/v<版本>`。
- 2026-12-20 已实跑验证：build 与 release 两个 job 全绿；release 资产已生成。
- 注意：CI 容器（`devkitpro/devkita64:latest`）的 libnx 与本地 `D:/Program_Files/mysys2/opt/devkitpro` 不同版本，**产物字节不同**：CI 版 1,699,896 B / sha256 `08372392…`，本地真机验证版 1,703,992 B / sha256 `6f6b37cb…`（同为 v1.5.3 源码）。源码一致，若要求字节级一致需固定工具链版本。
- `gh` 操作 GitHub 要走 Clash 代理：`export HTTPS_PROXY=http://127.0.0.1:7897 HTTP_PROXY=http://127.0.0.1:7897`。

## 6. 变更记录
- 2026-12-20：完整工具链定位为 `D:/Program_Files/mysys2/opt/devkitpro`；修正 `svcYield`；编译通过产物 `translatenx.ovl` 1,703,992 B，sha256 `b615f9c4b28089a6b2d89bc5869bfc34406bd107cc2d61bf9f6eee54caa39783`（含显示层 mutex 与 diagLog spinlock 修复，待上传验证）。
