# TranslateNX 项目长期记忆

## ⚠️ 强制工作流（每次改代码必做，不可省略）
用户多次强调"改完必须部署到 Switch"，我之前多次漏掉编译/部署就回复完成，这是严重错误。
**任何代码修改后，必须严格按以下顺序执行，缺一不可：**
1. **升版本号**：功能/修复改动后必须升级版本号（语义化：功能加→次版本+1，如 1.0.0→1.1.0；纯修 bug→修订号+1）。两处需同步：
   - `overlay/Makefile` 第16行 `APP_VERSION := x.y.z`
   - `overlay/source/main.cpp` 第957行 `OverlayFrame` 副标题 `"by SertAy - x.y.z"`
2. **编译**：在 MSYS2 环境 `make`（必须先 `make clean` 再 `make`），确认无 error 才继续。
3. **部署**：`curl.exe` FTP 上传 `translatenx.ovl` 到 `192.168.1.6`（见下方部署方法），确认字节数上传成功（exitCode 0）。
4. **回复**：只有在编译 + 部署都成功后才向用户报告"完成"。绝不能"改完代码就直接说好了"。
- ❌ 禁止：只改代码、只说"已修复/已完成"而不实际编译+部署。
- ❌ 禁止：假设"代码显然能编过"就跳过 make。
- ✅ 用户看重实际可运行的产物，不看重我口头确认。

## 编译方法
环境（与项目内不完整 devkitpro 区分）：
- **完整 devkitpro 路径**: `D:\Program_Files\mysys2\opt\devkitpro`（MSYS2 安装）
- **make**: `D:\Program_Files\mysys2\usr\bin\make.exe`
- ⚠️ 项目内 `e:\Project\TranslateNX\devkitpro/` 是不完整副本（缺编译器/规则），**绝不能作 DEVKITPRO**

PowerShell 编译命令（完整复制即可用）：
```powershell
cd e:\Project\TranslateNX\overlay
$env:PATH = "D:\Program_Files\mysys2\usr\bin;" + $env:PATH
$env:DEVKITPRO = "D:\Program_Files\mysys2\opt\devkitpro"
make clean
make
```
产出：`overlay/translatenx.ovl`（+ .elf / .nacp）。编译前需联网？否，工具链在本地。

## Switch 升级/部署方法
- **Switch IP**: 192.168.1.6，FTP 端口 21，匿名登录（user/pass = anonymous）
- **SD 卡 FTP 根**: `/1. SD卡:/`（中文目录名）
- **ovl 目标路径**: `/1. SD卡:/switch/.overlays/translate.ovl`
- 上传方式（经验证，2026-08-15）：
  - ❌ **PowerShell `FtpWebRequest` 会 551 失败**：sys-ftpd 不允许对带冒号中文路径 `1. SD卡:` 直接 STOR/CWD；且 `.NET Core/PowerShell 7` 无 `Encoding` 属性（.NET Framework 才有），无法 UTF-8 化路径。
  - ✅ **用 msys2 的 curl.exe 上传成功**：
    ```
    D:\Program_Files\mysys2\usr\bin\curl.exe -v --ftp-pasv --user "anonymous:anonymous" -T "e:/Project/TranslateNX/overlay/translatenx.ovl" "ftp://192.168.1.6/1.%20SD%E5%8D%A1%3A/switch/.overlays/translate.ovl"
    ```
    curl 会自动 CWD 进多层中文目录再 STOR，路径需 URL 编码（`1. SD卡:` → `1.%20SD%E5%8D%A1%3A`）。
  - ⚠️ 不要在 PowerShell 里用 `& $path ... | ...` 形式（会被 cmd 接管管道导致空输出），直接用完整路径调用 curl。
- sys-ftpd 不支持对中文路径 rename（返回 553），无法在服务器上 rename 备份
- 部署后：在 Switch 上退出并重新进入 overlay 加载器，再打开 TranslateNX
- ⚠️ **约定：每次修改完代码都必须部署到 Switch**（用户明确要求）。流程：改代码 → 编译 → FTP 上传 `translatenx.ovl` → 校验字节数。

## 已知坑
- **0x559 崩溃**: 无 `heap_size.bin` 时 HOS21+ 默认仅 4MB 堆，TranslateNX(1.2MB) 加载 OOM。
  - **用户实际设置值：40MB（`0x2800000` u64 LE，8 字节 `0 0 128 2 0 0 0 0`）**。这才是能正常工作的堆大小。
  - ⚠️ **错误教训**：本记忆曾误记成 16MB(0x1000000)，但 16MB/8MB 在 HOS21.2.0+Atmosphere1.11.2 下会让 **nx-ovlloader（420000000007E51A）启动即 fatal 2347-0009（PC=0 寄存器全0）**，连特斯拉菜单都进不去。千万不要再设 16MB/8MB。
  - 路径：`/1. SD卡:/config/nx-ovlloader/heap_size.bin`（u64 LE，8 字节）。OverlayHeapSize 枚举见 `libultrahand/libultra/include/tsl_utils.hpp:644`。

## ⚠️ SD 卡操作红线（2026-08-16 血的教训）
- **TranslateNX 的 overlay 是用户自己从网上下载/安装的，不是我本地编译部署的**。不要自作主张编一个 `translatenx.ovl` 去覆盖用户已装好的版本。
- **改 SD 卡任何东西前，先确认卡已挂载在可被电脑访问的盘符（之前是 F:），且改完用 `Test-Path` 验证落盘，再让用户重启**。之前多次因为用户在改完中途重启拔卡，导致修改没写进去，白忙活还以为没生效。
- **绝不给 nx-ovlloader 设过大 heap_size.bin**（16MB/8MB 会崩系统）。TranslateNX 用 40MB 没问题。
- 不要乱删 `.overlays/` 里用户装的文件（如 `ovlSysmodules.ovl` 那个 3 字节坏文件，虽然删了，但起因是我误设 heap 引发连锁问题）。
- **结论**：导致 2026-08-16 系统崩溃(2347-0009) 的真正原因 = 我误把 `heap_size.bin` 设成 16MB/8MB + 删了 `.overlays` 里用户文件，破坏了 nx-ovlloader 运行环境。用户重装大气层后恢复。不要再碰这些。
- **OCR 报"Görüntüde metin bulunamadı"**: OCR API 返回成功但无文字（非崩溃）。
  常见于相册(album applet)场景下 `capsscCaptureJpegScreenShot` 可能抓不到 album 画面/抓到空帧。
  触发逻辑：`ScreenshotWaitGui` 等 40 帧→`ScreenshotCapture::capture`→`runOcrSpace`/`runGoogleVision`。
  捕获层：`ViLayerStack_ApplicationForDebug` 优先，失败 fallback `ViLayerStack_Default`（见 `screenshot.cpp`）。

## 性能优化记录（2026-08-15，解决 OCR 慢）
- **症状**：OCR.space 识别一张 1280×720 截图要好几分钟。
- **根因 + 修复**（`overlay/source/`）：
  1. `http_client.cpp` 删除了自实现的 Google DNS 解析（`resolveDomainToIp` + `g_dnsCache/g_dnsMutex` + `configureCurl` 内的 `CURLOPT_RESOLVE` 块）。HOS21+ 下不需要此 hack，每次冷启动白等 1–10s。
  2. `http_client.cpp` `CURLOPT_TIMEOUT`：通用 15L→45L，multipart 20L→60L（给 OCR.space 排队留耐心）。
  3. `ocr.cpp` `runOcrSpace` 参数瘦身：`scale` 改 `false`（服务端不再先放大再 OCR，巨省时）；新增 `detectOrientation=false`；`OCREngine` 对 jpn/kor/chs/rus/bul/gre/tur 强制 `1`（CJK 专用引擎，比 2 快且准）；retry 由 3 次×1s 改为单次（失败直接返回让用户重按）。
  4. **保留** `isOverlayRequired=true`：`ocrSpaceExtractLines` 依赖 bounding box 做行定位，关掉会渲染错位。
- **预期效果**：Free 计划 30s–5min → 3–8s；Pro 计划 1–3s。
- **未做（远期）**：截图降分辨率（HOS `capsscCaptureJpegScreenShot` 无 quality 参数，硬降需自己重压 JPEG）；换 Google Vision（已有 `runGoogleVision`，有 key 即更快）。

## 局部识别区域功能（2026-08-15 新增）
- **需求**：默认全屏识别；用户可开启"局部识别"并自己框一个区域，用按键把区域挪上去。
- **实现**（`overlay/source/` + `overlay/include/`）：
  - `config.hpp`：`OcrRegion{x,y,w,h(归一化 0..1)}`，`Config.ocrRegion`（`enabled` 默认 `false` = 全屏）。
  - `screenshot.cpp`：新增 `Screenshot::regionCrop(rx,ry,rw,rh)` —— stb_image 解码整图 JPEG→按区域裁 RGB→stb_image_write 重编码小 JPEG；并记录 `regionX/Y/W/H`（整图偏移）供 OCR box 还原。**必须在全局命名空间实现**（不能放 `namespace ScreenshotCapture` 内，否则报 "not in namespace enclosing Screenshot"）。
  - `main.cpp`：
    - `ScreenshotWaitGui::update` 截图后 `if(g_config.ocrRegion.enabled) shot.regionCrop(...)`；`g_lastShot` 保存裁剪后截图（含偏移）。
    - `doTranslate`：OCR 返回的 box 是相对小图的，用 `g_lastShot.regionX/Y/W/H` 映射回整图(1280×720)归一化坐标。
    - 新增 `RegionEditorGui`：全屏红框编辑，方向键移动整块、ZL/ZR 改宽、X/Y 改高、`Minus(-)` 开关局部识别、A 保存(写 config) B 取消。
    - `SettingsGui` 新增"识别区域"Category + 入口项。
  - `config.cpp`：`region_x/y/w/h/enabled` 读写（`[OCR]` 段）。
  - 默认区域是底部对话框，但默认 `enabled=false`（用户要时再开）。
- **坐标约定**：所有 box 用归一化 0..1；`OcrWord.{x,y,w,h}` 也是归一化；渲染用整图坐标。
- ⚠️ **重要编译结论**：Makefile 的 `-I` 顺序是 `lib/libultrahand/libtesla/include` 在 `overlay/lib` 之前，所以 `#include "tesla.hpp"` 实际用**新版 libultrahand tesla**（有 `setValueColor`/`swapTo`/`ult` 命名空间）。**之前误以为别人 OpenAI 代码编译不过，实际是 libultrahand tesla 文件缺失导致回退到老版 overlay/lib/tesla.hpp 的假象**；现在文件齐了，别人的 OpenAI 代码（含 `drawString(string)` 等）用的是新版 tesla，能正常编译。**不要去改别人的 OpenAI 功能代码**。

## 重要：别人新增的功能（OpenAI Vision/OCR/Translate）
- 这些代码（`main.cpp` 里的 `editOcrItem->setValueColor`、`ScrollText::draw` 的 `drawString(string)`、`tsl::swapTo<T>(SwapDepth(10))`、`ult::useHapticFeedback` 等）是**别人提交的**，依赖 libultrahand 新版 tesla。
- **不要修改这些代码**（用户明确说"这些是别人新增的功能"）。它们在新版 tesla 下能正常编译。
- 我新增功能时只动：新增独立类(`RegionEditorGui`)、新增 list item、新增全局变量声明、改写 OCR box 还原循环——不触碰别人函数体。

