# MoeTranslate（手机局域网 OCR/翻译）配置说明

`ocr_api=moe` 这条链路：**Switch overlay 截游戏画面 → 本机裁剪 JPEG → 通过局域网 POST 给手机 → 手机用本机 OCR 识别并按手机端勾选的翻译源翻译 → 返回译文 JSON → overlay 直接显示**。

关键特性：**OCR 和翻译都在手机上完成**，Switch 端不走任何云 OCR / 翻译 API。所以 `ocr_api=moe` 时，`translate_api`、`openai_*`、`deepl_api_key`、`google_trans_api_key` 等**全部不生效**（`main.cpp` 的 moe 分支拿到 `translatedText` 后直接 return，不再走本地翻译流程）。

手机端协议的唯一权威文档：`D:/My_Project/MoeTranslate-master/docs/ocr-api.md`。

---

## 1. 手机端：开启服务

1. App「**我的 / 设置**」→「**工具**」→「**OCR 翻译服务**」。
2. 点「**开启服务**」→ 前台服务常驻，通知/页面会显示**访问地址** `<BASE>`，形如 `http://192.168.1.4:8899`。
3. 端口默认 `8899`（占用时自动顺延，页面显示真实端口；可在页面改端口，重启服务生效）。
4. 手机和 Switch 必须在**同一个 Wi-Fi 局域网**。
5. 页面「**翻译源（独立配置）**」逐源勾选本服务用的翻译源（含预翻译译文库），**不跟随浮窗多源设置**，存本机 `ocr_api_state`，改完立即生效。译文末尾 `[短来源名]` 标签默认关闭 → 返回纯译文，Switch 显示更干净。
6. 保活：开机自启、覆盖安装后自动拉起、被杀后看门狗重连；只有手动「停止服务」才关掉自启。
7. 「局域网设备发现」→「扫描在线设备」可列出同网已开服务的手机（UDP 8898），能一键复制地址，或点「**设为服务器**」直接把 Switch 的 `moe_ocr_base_url` 改成该手机地址。

> 多源越多越慢：3 源约 2.4s/次且服务端串行锁，单源约 1.2s/轮。想要低延迟就少勾几个源或换快源。

## 2. Switch 端：config.ini

生效路径是 **`sdmc:/config/translate/config.ini`**（`overlay/source/config.cpp` 里的 `CONFIG_PATH`），FTP 下为 `/1. SD卡:/config/translate/config.ini`。项目根目录那个 `config.ini` 只是本地备份/示例，**不是生效文件**。

最小必要配置：

```ini
ocr_api=moe
moe_ocr_base_url=http://192.168.1.4:8899
src_lang=ja
dst_lang=zh
ui_lang=zh
```

- `ocr_api` 可选：`ocrspace` / `googlevision` / `openai` / `moe`。
- `moe_ocr_base_url` 填手机页面显示的 `<BASE>`，**不要带 `/ocr`**（代码会自动拼 `url += "/ocr"`，并去掉末尾多余的 `/`）。IP 变了只改这一行。
- `src_lang` / `dst_lang` 在 moe 模式下**仅作显示标注**，实际识别语言和翻译目标语言跟随手机 App 的 `Source_Language` / `Target_Language` 设置。
- 其余字段（各 API key、region_* 选区、display_* 浮窗位置、hud_* 字号样式）照常读取，但**翻译相关 key 在 moe 模式下被忽略**。

当前卡上实测值（脱敏，2026-12-20）：`ocr_api=moe`、`moe_ocr_base_url=http://192.168.1.4:8899`、`src_lang=ja`、`dst_lang=zh`、`ui_lang=zh`、区域 `0.1461/0.7389/0.7203/0.2472`、显示 `0.3625/0.6403/0.6250/0.1472`。**真实 API key 不写进文档，也不写进日志。**

### 改配置的三种方式

1. **overlay 设置界面**：Settings → OCR API 选「**MoeTranslate Phone OCR**」；「**MoeTranslate 手机地址**」用自绘键盘编辑（方向键 + A 输入、X 删除、Y 空格、+ 完成、B 取消），保存会写回 `config.ini`。
2. **PC 经 FTP 直改**（最快）：
   ```bash
   B="ftp://192.168.1.7:21/1.%20SD%E5%8D%A1%3A"
   curl -s "$B/config/translate/config.ini" -o config.ini
   # 只改 moe_ocr_base_url 那一行，其余原样保留
   curl -s -T config.ini "$B/config/translate/config.ini"
   ```
   注意：文件里中文注释是 UTF-8，Windows 终端会显示乱码，**不要转码后写回**，否则注释与其它行会变。
3. **手机 App 的「Switch 插件配置（TranslateNX）」卡片**：读 Switch 配置 → 逐项编辑 → 保存，或点「设为服务器」/「用本机作 Switch 服务器」一步改写地址；只替换等号后的值，保留注释、键顺序、换行。

## 3. 协议（排错用）

| 项 | 值 |
| --- | --- |
| 请求 | `POST <BASE>/ocr`，`Content-Type: image/jpeg`，**body 是裸 JPEG 二进制**（不是 Base64、不是 multipart），≤20MB |
| 响应 | `{"ok":true,"sourceText":"…","translatedText":"…","multiSource":true,"outputs":[],"sources":[],"elapsedMs":…}` |
| 显示 | overlay 取 `translatedText`，按行拆分显示；`sourceText` 用于自动模式的"原文未变"去重 |
| 健康检查 | `GET <BASE>/ping` → `{"ok":true,"service":"moe-ocr-api","version":1}` |
| 查翻译源 | `GET <BASE>/sources` → 本机独立勾选的源列表 |

代码位置：`overlay/source/ocr.cpp` 的 `runMoeTranslate()`（拼 `/ocr`、发裸二进制、解析 JSON、空文本视为无字成功结果）；`overlay/source/main.cpp` 的 moe 分支（跳过本地翻译、直接 `splitRemoteTranslation`）。

快速自检：

```bash
curl "http://192.168.1.4:8899/ping"
curl "http://192.168.1.4:8899/sources"
curl -X POST "http://192.168.1.4:8899/ocr" -H "Content-Type: image/jpeg" --data-binary @截图.jpg
```

## 4. 常见故障对照

| overlay 报错（来自 `runMoeTranslate`） | 原因 / 处理 |
| --- | --- |
| `MoeTranslate: 手机服务地址未设置` | `moe_ocr_base_url` 为空，或设置页没保存 |
| `MoeTranslate: 手机连接失败 — …` | 手机服务没开、IP/端口变了、不同 Wi-Fi、防火墙；先 `curl <BASE>/ping` |
| `MoeTranslate: HTTP 400` | 手机端没勾选任何翻译源（`/ocr` 返回 400 未配置翻译源） |
| `MoeTranslate: HTTP 413` | 图片超 20MB（正常 1280×720 裁剪 JPEG 远小于此） |
| `MoeTranslate: 手机返回的 JSON 无效` | 地址指到别的服务，或手机端版本过旧 |
| （空译文不再报错） | 手机返回空译文 = 画面本来没字 / 预翻译库未命中，属正常结果：`runMoeTranslate` 连原文一起清空、走上层"无文字"分支并降为空闲节流，**不闪红字**（v1.5.3 起）。即使有原文误识别，也按空画面处理 |

另外：
- **译文一直不刷新**：先确认手机 `/ping` 通，再确认 `moe_ocr_base_url` 与手机页面显示的访问地址一致（手机 IP 会因 DHCP 变化，历史就从 `192.168.1.10` 变到 `192.168.1.5`、现在是 `192.168.1.4`）。
- **每轮很慢**：手机端多源翻译是瓶颈（~1.2–2.4s），overlay 侧已有 FNV-1a64 JPEG 去重和自适应间隔，优先在手机端减源。
- 诊断日志 `/switch/TranslateNX_diag.txt` 里 `worker done err=0 lines=N` 表示本轮拿到 N 行译文；`worker skip: frame unchanged` 是画面去重，正常。
