// Switch Translate Overlay — L+R+ZL ile aç
// TESLA_INIT_IMPL sadece bu dosyada tanımlanıyor (tek implementation unit)
#define TESLA_INIT_IMPL
#include "tesla.hpp"

#include "config.hpp"
#include "screenshot.hpp"
#include "http_client.hpp"
#include "ocr.hpp"
#include "translate.hpp"
#include "fullscreen.hpp"
#include "webconfig.hpp"
#include "pretranslate.hpp"
#include "pretranslate_online.hpp"

#include <string>
#include <sstream>
#include <thread>
#include <atomic>
#include <mutex>
#include <algorithm>
#include <cstdio>
#include <cstdarg>
#include <cstring>
extern "C" void* sbrk(intptr_t increment);
#include <cctype>
#include <malloc.h>
#include <sys/stat.h>
#include <dirent.h>
#include <switch.h>

// ─── Global durum ─────────────────────────────────────────────────────────
static Config            g_config;
static std::atomic<bool> g_translating{false};
static std::mutex        g_resultMutex;
static std::vector<OcrWord> g_ocrWords;
static std::vector<std::string> g_translatedLines;
static std::string       g_errorText;
static std::string       g_originalText;

// 按手机 API 返回的换行拆分译文，保留多源结果的逐行显示。
static std::vector<std::string> splitRemoteTranslation(const std::string& text) {
    std::vector<std::string> lines;
    std::stringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(line);
    }
    if (lines.empty() && !text.empty()) lines.push_back(text);
    return lines;
}
static Screenshot        g_lastShot;   // 裁剪后的截图（含 regionX/Y/W/H，用于 OCR box 还原）
static bool              g_autoMode = false;
static std::string       g_lastAutoSourceText;
// 自适应检测间隔（帧）：刚翻完一句马上再查下一句；画面完全没变时降频；出错时也快速重试
static constexpr int     AUTO_CAPTURE_INTERVAL_ACTIVE = 1;   // ≈100ms (HUD 10fps)
static constexpr int     AUTO_CAPTURE_INTERVAL_IDLE   = 5;   // ≈0.5s
static constexpr int     AUTO_CAPTURE_INTERVAL_ERROR  = 2;   // ≈0.2s
static std::atomic<int>  g_workerOutcome{0};                 // 0=有新结果 1=画面/文字没变 2=出错
static std::atomic<bool> g_lastTranslateNoChange{false};     // 本轮是否因原文未变而跳过更新
// 手机端偶发返回空译文（OCR 抖动/在线源超时/预翻译未命中），此时不应立刻抹掉上一条译文。
// 记录上次显示非空译文的时刻；宽限期由 g_config.hudEmptyGraceMs 控制（0=永不自动清空）。
static u64               g_lastNonEmptyTranslationTick = 0;
static std::string       g_selfOverlayPath;    // 当前 .ovl 路径，用于重新拉起自己进入 --hud / --region 模式
static u64               g_diagStartTick = 0;
static u64               g_hudStartTick = 0;  // HUD 本次打开时刻（“自动翻译已开启”提示只显示一次）
static bool              g_editDisplayRegion = false; // true: 选区编辑器编辑“翻译显示区域”；false: 编辑“OCR 识别区域”

// 把运行诊断追加到 sdmc:/switch/TranslateNX_diag.txt（排查 HUD 启动/焦点/耗时用）
// 主线程和 worker 线程都会写：newlib 的 FILE 操作非线程安全，且每次 fopen/fclose 都会
// malloc/free 一个 FILE + 缓冲区，双线程并发会在 8MB 堆里累积碎片（blocks 从 726 涨到 1130）。
// 用 spinlock 串行化（POD 原子标志，静态零初始化，可在任何静态对象构造前安全使用）。
static std::atomic_flag g_diagLock = ATOMIC_FLAG_INIT;
static void diagLog(const char* fmt, ...) {
    while (g_diagLock.test_and_set(std::memory_order_acquire)) svcSleepThread(0);
    FILE* f = fopen("sdmc:/switch/TranslateNX_diag.txt", "a");
    if (!f) { g_diagLock.clear(std::memory_order_release); return; }
    if (g_diagStartTick != 0) {
        const u64 ms = armTicksToNs(svcGetSystemTick() - g_diagStartTick) / 1000000ULL;
        fprintf(f, "[%llu ms] ", (unsigned long long)ms);
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
    g_diagLock.clear(std::memory_order_release);
}

// 追加堆/进程内存诊断（mallinfo + svcGetInfo）
static void diagHeap(const char* tag) {
    struct mallinfo mi = mallinfo();
    u64 usedMem = 0, totalMem = 0;
    svcGetInfo(&usedMem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&totalMem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    diagLog("%s heap(arena=%zu used=%zu free=%zu blocks=%zu top=%zu brk=%p) mem=%llu/%llu",
            tag, mi.arena, mi.uordblks, mi.fordblks, mi.ordblks, mi.keepcost, sbrk(0),
            (unsigned long long)usedMem, (unsigned long long)totalMem);
}

// 解析当前 overlay 自身的 .ovl 路径：UltraHand 启动 overlay 时 argv[0] 为文件名。
static std::string resolveSelfOverlayPath(int argc, char** argv) {
    const std::string dir = "sdmc:/switch/.overlays/";
    if (argc > 0 && argv[0] && argv[0][0]) {
        std::string a = argv[0];
        std::string full = (a.find('/') != std::string::npos || a.find(':') != std::string::npos) ? a : (dir + a);
        FILE* f = fopen(full.c_str(), "rb");
        if (f) { fclose(f); return full; }
    }
    const char* names[] = {"translate.ovl", "translatenx.ovl", "TranslateNX.ovl"};
    for (const char* n : names) {
        std::string p = dir + n;
        FILE* f = fopen(p.c_str(), "rb");
        if (f) { fclose(f); return p; }
    }
    return dir + "translate.ovl";
}

// 以指定参数重新拉起本 overlay：--hud = 常驻透明顶栏（边玩边翻译），--region = 全屏触摸选区。
static void relaunchSelf(const char* args) {
    tsl::setNextOverlay(g_selfOverlayPath, args);
    tsl::Overlay::get()->close();
}

// ─── Yardımcı Fonksiyon: UI Çevirisi (tr / en / zh) ──────────────────────
static std::string L(const std::string& tr, const std::string& en, const std::string& zh) {
    if (g_config.uiLang == "EN") return en;
    if (g_config.uiLang == "ZH") return zh;
    return tr;
}

// ─── Forward declarations ─────────────────────────────────────────────────
class SetupGui;
class TranslateGui;
class SettingsGui;
class RegionEditorGui;
class OnScreenOverlayGui;
class FullscreenGui;

void reloadOverlay();
static void resetTranslationState();
static std::vector<std::string> wrapToWidth(tsl::gfx::Renderer* renderer, const std::string& text, u32 fontSize, s32 maxWidth);

// ─── Arka planda çeviri yap ────────────────────────────────────────────────
static void doTranslate(std::vector<uint8_t> jpegData, bool automaticMode = false) {
    if (automaticMode) g_lastTranslateNoChange.store(false, std::memory_order_release);
    if (!automaticMode) {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        g_ocrWords.clear();
        g_translatedLines.clear();
        g_errorText.clear();
        g_originalText.clear();
    }

    if (jpegData.empty()) {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        g_errorText    = L("OCR Hatası: Ekran görüntüsü alınamadı", "OCR Error: Screenshot could not be captured", "OCR 错误：无法截取屏幕");
        g_translating  = false;
        return;
    }

    OcrResult ocr;
    if (g_config.ocrApi == OcrApi::GoogleVision) {
        if (g_config.visionApiKey.empty()) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            g_errorText   = L("OCR Hatası: Google Vision API key girilmemiş", "OCR Error: Google Vision API key is missing", "OCR 错误：未填写 Google Vision API 密钥");
            g_translating = false;
            return;
        }
        ocr = Ocr::runGoogleVision(jpegData, g_config.visionApiKey, g_config.srcLang);
    } else if (g_config.ocrApi == OcrApi::OpenAiVision) {
        if (g_config.openaiVisionApiKey.empty() || g_config.openaiVisionBaseUrl.empty() || g_config.openaiModel.empty()) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            g_errorText   = L("OCR Hatası: OpenAI Vision ayarları eksik", "OCR Error: OpenAI Vision settings missing", "OCR 错误：未填写 OpenAI Vision 设置");
            g_translating = false;
            return;
        }
        ocr = Ocr::runOpenAiVision(jpegData, g_config.openaiVisionApiKey, g_config.openaiVisionBaseUrl, g_config.openaiModel, g_config.srcLang);
    } else if (g_config.ocrApi == OcrApi::MoeTranslate) {
        ocr = Ocr::runMoeTranslate(jpegData, g_config.moeOcrBaseUrl);
    } else {
        ocr = Ocr::runOcrSpace(jpegData, g_config.ocrApiKey, g_config.srcLang);
    }

    if (!ocr.success) {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        g_errorText   = ocr.errorMsg;
        g_translating = false;
        return;
    }

    const std::string sourceText = ocr.fullText;
    {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        if (automaticMode && sourceText == g_lastAutoSourceText) {
            g_errorText.clear();
            g_translating = false;
            g_lastTranslateNoChange.store(true, std::memory_order_release);
            return;
        }
    }

    if (automaticMode && sourceText.empty()) {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        g_lastAutoSourceText.clear();
        g_originalText.clear();
        g_ocrWords = ocr.words;
        // 空译文宽限期由设置项 hud_empty_grace_ms 控制：
        // 0 = 永不自动清空（一直保留上一条译文）；>0 = 该毫秒数内保留，超期才清空（真·无字过场画面才隐藏）。
        const u64 graceMs = (u64)g_config.hudEmptyGraceMs;
        const u64 elapsedMs = (g_lastNonEmptyTranslationTick != 0)
            ? armTicksToNs(svcGetSystemTick() - g_lastNonEmptyTranslationTick) / 1000000ULL
            : UINT64_MAX;
        if (graceMs == 0 || elapsedMs >= graceMs) {
            g_translatedLines.clear();
        }
        g_errorText.clear();
        g_translating = false;
        g_lastTranslateNoChange.store(true, std::memory_order_release);
        return;
    }

    if (g_config.ocrApi == OcrApi::MoeTranslate) {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        if (automaticMode) g_lastAutoSourceText = sourceText;
        g_originalText = sourceText;
        g_ocrWords = ocr.words;
        g_translatedLines = splitRemoteTranslation(ocr.translatedText);
        if (!g_translatedLines.empty()) g_lastNonEmptyTranslationTick = svcGetSystemTick();
        g_errorText.clear();
        g_translating = false;
        diagLog("moe result srcLen=%zu trLen=%zu lines=%zu src=%.120s tr=%.200s",
                sourceText.size(), ocr.translatedText.size(), g_translatedLines.size(),
                sourceText.c_str(), ocr.translatedText.c_str());
        return;
    }

    std::vector<std::string> linesToTranslate;
    std::vector<OcrWord> filteredWords;
    // 若截图做了局部裁剪，把 OCR 返回(相对小图)的归一化 box 还原回整图(1280x720)坐标
    const Screenshot& rs = g_lastShot;
    for (const auto& w : ocr.words) {
        OcrWord rw = w;
        if (rs.regionW > 0 && rs.regionH > 0) {
            rw.x = (rs.regionX + w.x * rs.regionW) / 1280.0f;
            rw.y = (rs.regionY + w.y * rs.regionH) / 720.0f;
            rw.w = (w.w * rs.regionW) / 1280.0f;
            rw.h = (w.h * rs.regionH) / 720.0f;
        }
        linesToTranslate.push_back(rw.text);
        filteredWords.push_back(rw);
    }

    // Built-in pre-translation: check local library first; only unmatched lines go to translate API.
    std::vector<std::string> preLines(filteredWords.size());
    size_t preHits = 0;
    if (g_config.pretranslateEnabled && !filteredWords.empty()) {
        std::vector<std::string> queries;
        queries.reserve(filteredWords.size());
        for (const auto& w : filteredWords) queries.push_back(w.text);
        auto hits = PreTranslate::lookup(queries, g_config.pretranslatePath, g_config.pretranslateThreshold);
        for (size_t i = 0; i < hits.size() && i < preLines.size(); ++i) {
            if (!hits[i].translation.empty()) { preLines[i] = hits[i].translation; ++preHits; }
        }
    }
    std::vector<size_t> mapIdx;
    if (preHits > 0) {
        linesToTranslate.clear();
        for (size_t i = 0; i < filteredWords.size(); ++i) {
            if (preLines[i].empty()) {
                mapIdx.push_back(i);
                linesToTranslate.push_back(filteredWords[i].text);
            }
        }
        if (linesToTranslate.empty()) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            if (automaticMode) g_lastAutoSourceText = sourceText;
            g_originalText = sourceText;
            g_ocrWords = filteredWords;
            g_translatedLines = preLines;
            if (!g_translatedLines.empty()) g_lastNonEmptyTranslationTick = svcGetSystemTick();
            g_errorText.clear();
            g_translating = false;
            diagLog("pretranslate all hit=%zu/%zu path=%.60s", preHits, filteredWords.size(), g_config.pretranslatePath.c_str());
            return;
        }
    }

    TranslateResult tr;
    std::string langPair = g_config.srcLang + "|" + g_config.dstLang;
    if (g_config.translateApi == TranslateApi::DeepL) {
        if (g_config.deeplApiKey.empty()) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            g_errorText   = L("Çeviri Hatası: DeepL API key girilmemiş", "Translation Error: DeepL API key is missing", "翻译错误：未填写 DeepL API 密钥");
            g_translating = false;
            return;
        }
        std::string deeplSource = g_config.srcLang;
        std::transform(deeplSource.begin(), deeplSource.end(), deeplSource.begin(), ::toupper);
        std::string deeplTarget = g_config.dstLang;
        std::transform(deeplTarget.begin(), deeplTarget.end(), deeplTarget.begin(), ::toupper);
        tr = Translate::runDeepL(linesToTranslate, g_config.deeplApiKey, deeplSource, deeplTarget);
    } else if (g_config.translateApi == TranslateApi::GoogleCloud) {
        if (g_config.googleTransApiKey.empty()) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            g_errorText   = L("Çeviri Hatası: Google Cloud API key girilmemiş", "Translation Error: Google Cloud API key is missing", "翻译错误：未填写 Google Cloud API 密钥");
            g_translating = false;
            return;
        }
        tr = Translate::runGoogleCloud(linesToTranslate, g_config.googleTransApiKey, g_config.srcLang, g_config.dstLang);
    } else if (g_config.translateApi == TranslateApi::OpenAiTranslate) {
        if (g_config.openaiTransApiKey.empty() || g_config.openaiTransBaseUrl.empty() || g_config.openaiTransModel.empty()) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            g_errorText   = L("Çeviri Hatası: OpenAI Translate ayarları eksik", "Translation Error: OpenAI Translate settings missing", "翻译错误：未填写 OpenAI Translate 设置");
            g_translating = false;
            return;
        }
        tr = Translate::runOpenAiTranslate(linesToTranslate, g_config.openaiTransApiKey, g_config.openaiTransBaseUrl, g_config.openaiTransModel, g_config.srcLang, g_config.dstLang);
    } else {
        tr = Translate::runMyMemory(linesToTranslate, langPair);
    }

    std::lock_guard<std::mutex> lk(g_resultMutex);
    g_originalText = sourceText;
    g_ocrWords = filteredWords;
    if (tr.success) {
        if (automaticMode) g_lastAutoSourceText = sourceText;
        if (preHits > 0 && !mapIdx.empty() && mapIdx.size() == tr.translatedLines.size()) {
            g_translatedLines = preLines;
            for (size_t k = 0; k < mapIdx.size(); ++k) g_translatedLines[mapIdx[k]] = tr.translatedLines[k];
        } else {
            g_translatedLines = tr.translatedLines;
        }
        if (!g_translatedLines.empty()) g_lastNonEmptyTranslationTick = svcGetSystemTick();
        g_errorText.clear();
    } else if (preHits > 0) {
        // translate API failed, but pre-translate hits are still usable
        if (automaticMode) g_lastAutoSourceText = sourceText;
        for (size_t i = 0; i < preLines.size(); ++i) {
            if (!preLines[i].empty()) g_translatedLines.push_back(preLines[i]);
        }
        g_errorText.clear();
    } else {
        g_errorText = tr.errorMsg;
    }
    g_translating = false;
    if (preHits > 0) diagLog("pretranslate hit=%zu/%zu path=%.60s", preHits, filteredWords.size(), g_config.pretranslatePath.c_str());
}

// ─── 异步翻译工作线程：截屏 + 裁剪 + OCR / HTTP 翻译全部放到后台线程 ──────
// 原来 doTranslate 在 Gui::update() 里同步执行（curl 阻塞数秒），期间 overlay 主循环
// 完全卡死；现在主线程只负责按帧调度，后台线程一次跑一个任务，主线程继续每帧刷新，
// 且截屏/裁剪（stb 解码+重编码 JPEG）也不再占用主线程。
static std::atomic<bool> g_workerBusy{false};
static bool              g_workerThreadAlive = false;
static bool              g_workerEventCreated = false;
static Thread            g_workerThread = {};
static Event             g_workerEvent = {};
static std::atomic<bool> g_workerQuit{false};
static std::atomic<u64>  g_lastSentHash{0};   // 上一次真正发给 OCR 的裁剪后 JPEG 哈希（相同画面跳过上传）

static u64 fnv1a64(const std::vector<uint8_t>& data) {
    u64 h = 1469598103934665603ULL;
    for (uint8_t b : data) { h ^= b; h *= 1099511628211ULL; }
    return h;
}

static int hudMaxBarHeightPx();

static void translateWorkerMain(void*);

static void translateWorkerMain(void*) {
    auto stopQuiet = [](bool failed, const char* what) {
        if (failed) {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            g_errorText = L("OCR Hatası: Ekran görüntüsü alınamadı", "OCR Error: Screenshot could not be captured", "OCR 错误：无法截取屏幕");
        }
        diagLog(what);
        g_workerOutcome.store(failed ? 2 : 1, std::memory_order_release);
        g_translating = false;
        g_workerBusy.store(false, std::memory_order_release);
    };

    // 诊断开关：SD 根目录放 translate_nocapture.flag 时跳过截屏（用于隔离 capssc 与主线程渲染冲突）
    if (FILE* nf = fopen("sdmc:/switch/translate_nocapture.flag", "rb")) {
        fclose(nf);
        g_workerOutcome.store(1, std::memory_order_release);
        g_translating = false;
        g_workerBusy.store(false, std::memory_order_release);
        return;
    }

    auto shot = ScreenshotCapture::capture(65);
    if (!shot.hasImage()) {
        // 记录具体失败阶段：哪个 malloc 失败 / capssc 返回码 / jpegSize
        static int s_capFails = 0;
        ++s_capFails;
        diagLog("capture FAILED reason=%s rc=0x%08x size=%zu", shot.failReason ? shot.failReason : "unknown",
                (unsigned)shot.failRc, shot.failSize);
        if (s_capFails <= 3 || s_capFails % 30 == 0) {
            stopQuiet(true, "capture FAILED (empty jpeg)");
        } else {
            g_workerOutcome.store(2, std::memory_order_release);
            g_translating = false;
            g_workerBusy.store(false, std::memory_order_release);
        }
        return;
    }

    // 裁掉自己画的顶部译文条（按当前字号动态计算高度），否则 OCR 会读到顶栏文字自我循环
    const float kHudBarSafeBottom = (float)hudMaxBarHeightPx() / 720.0f;
    float rx = 0.0f, ry = kHudBarSafeBottom, rw = 1.0f, rh = 1.0f - kHudBarSafeBottom;
    if (g_config.ocrRegion.enabled) {
        rx = g_config.ocrRegion.x;
        rw = g_config.ocrRegion.w;
        const float top = std::max(g_config.ocrRegion.y, kHudBarSafeBottom);
        const float bottom = g_config.ocrRegion.y + g_config.ocrRegion.h;
        if (bottom - top > 0.05f) {
            ry = top;
            rh = bottom - top;
        }
    }
    if (rw > 0.0f && rh > 0.0f) {
        shot.regionCrop(rx, ry, rw, rh);
    }
    // 自定义“翻译显示区域”若落在 OCR 裁剪范围内，会把自己显示的译文涂黑排除，避免自我循环
    if (g_config.displayRegion.enabled) {
        shot.maskNormalizedRect(g_config.displayRegion.x, g_config.displayRegion.y,
                                g_config.displayRegion.w, g_config.displayRegion.h);
    }
    // 堆不够时 regionCrop/maskNormalizedRect 会跳过而不是崩溃：本轮直接放弃，避免上传空/半成品图
    if (shot.oom || shot.jpegData.empty()) {
        if (shot.oom) diagHeap("worker crop OOM");
        std::lock_guard<std::mutex> lk(g_resultMutex);
        g_errorText = L("Bellek yetersiz: ekran görüntüsü işlenemedi", "Out of memory: screenshot could not be processed", "内存不足：无法处理截图");
        diagLog("worker crop OOM skip");
        g_workerOutcome.store(2, std::memory_order_release);
        g_translating = false;
        g_workerBusy.store(false, std::memory_order_release);
        return;
    }

    // 画面与上次上传的裁剪图完全一致 → 不再请求手机 OCR/翻译（静止对话时省掉无效请求）
    const u64 h = fnv1a64(shot.jpegData);
    if (h == g_lastSentHash.load(std::memory_order_acquire)) {
        g_workerOutcome.store(1, std::memory_order_release); // 画面没变 → 主线程走降频间隔
        stopQuiet(false, "worker skip: frame unchanged");
        return;
    }
    g_lastSentHash.store(h, std::memory_order_release);

    g_lastShot = std::move(shot);
    doTranslate(std::move(g_lastShot.jpegData), true);
    {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        const bool err = !g_errorText.empty();
        diagLog("worker done err=%d lines=%zu msg=%.80s", (int)err, g_translatedLines.size(), g_errorText.c_str());
        if (err) g_workerOutcome.store(2, std::memory_order_release);
        else if (g_lastTranslateNoChange.load(std::memory_order_acquire)) g_workerOutcome.store(1, std::memory_order_release);
        else g_workerOutcome.store(0, std::memory_order_release);
    }
    g_workerBusy.store(false, std::memory_order_release);
}

// 常驻后台翻译线程：只创建一次，之后每轮通过 UEvent 唤醒执行一次 translateWorkerMain。
// 之前每轮都 threadCreate + threadClose（约 1 秒一次），长时间运行后主线程会出现
// nvFenceWait/Instruction Abort 崩溃（crash_reports 15:20、15:32），改为常驻线程规避。
static void translateWorkerLoop(void*) {
    for (;;) {
        eventWait(&g_workerEvent, UINT64_MAX);
        eventClear(&g_workerEvent);
        if (g_workerQuit.load(std::memory_order_acquire)) break;
        if (!g_workerBusy.load(std::memory_order_acquire)) continue;
        translateWorkerMain(nullptr);
    }
}

static bool startTranslateWorker() {
    if (g_workerThreadAlive) return true;
    if (!g_workerEventCreated) {
        eventCreate(&g_workerEvent, false);
        g_workerQuit.store(false, std::memory_order_release);
        g_workerEventCreated = true;
    }
    // 线程栈也从堆里出：256KB→128KB，给截屏/裁剪腾出一半余量（失败时再退到更小的栈）
    static const size_t kStackSizes[] = {0x20000, 0x18000, 0x30000, 0x40000};
    Result rcCreate = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    Result rcStart  = rcCreate;
    size_t stackUsed = 0;
    for (size_t sz : kStackSizes) {
        rcCreate = threadCreate(&g_workerThread, translateWorkerLoop, nullptr, nullptr, sz, 0x2c, -2);
        if (R_FAILED(rcCreate)) continue;
        rcStart = threadStart(&g_workerThread);
        if (R_SUCCEEDED(rcStart)) { stackUsed = sz; break; }
        threadClose(&g_workerThread);
    }
    if (R_SUCCEEDED(rcCreate) && R_SUCCEEDED(rcStart)) {
        g_workerThreadAlive = true;
        diagLog("worker spawn OK stack=%zu (persistent)", stackUsed);
        return true;
    }
    diagLog("worker spawn FAILED create=0x%08x(m=%u d=%u) start=0x%08x(m=%u d=%u)",
            (unsigned)rcCreate, (unsigned)R_MODULE(rcCreate), (unsigned)R_DESCRIPTION(rcCreate),
            (unsigned)rcStart, (unsigned)R_MODULE(rcStart), (unsigned)R_DESCRIPTION(rcStart));
    return false;
}

static void stopTranslateWorker() {
    if (!g_workerThreadAlive) return;
    g_workerQuit.store(true, std::memory_order_release);
    eventFire(&g_workerEvent);
    threadWaitForExit(&g_workerThread);
    threadClose(&g_workerThread);
    g_workerThreadAlive = false;
}

// ═══════════════════════════════════════════════════════════════════════════
std::string getLanguageName(const std::string& code) {
    if (code == "TR") return L("Türkçe", "Turkish", "土耳其语");
    if (code == "EN") return L("İngilizce", "English", "英语");
    if (code == "JA") return L("Japonca", "Japanese", "日语");
    if (code == "KO") return L("Korece", "Korean", "韩语");
    if (code == "ZH") return L("Çince", "Chinese", "中文");
    if (code == "DE") return L("Almanca", "German", "德语");
    if (code == "FR") return L("Fransızca", "French", "法语");
    if (code == "ES") return L("İspanyolca", "Spanish", "西班牙语");
    if (code == "IT") return L("İtalyanca", "Italian", "意大利语");
    if (code == "RU") return L("Rusça", "Russian", "俄语");
    if (code == "BG") return L("Bulgarca", "Bulgarian", "保加利亚语");
    if (code == "CS") return L("Çekçe", "Czech", "捷克语");
    if (code == "DA") return L("Danca", "Danish", "丹麦语");
    if (code == "NL") return L("Felemenkçe", "Dutch", "荷兰语");
    if (code == "FI") return L("Fince", "Finnish", "芬兰语");
    if (code == "EL") return L("Yunanca", "Greek", "希腊语");
    if (code == "HU") return L("Macarca", "Hungarian", "匈牙利语");
    if (code == "PL") return L("Lehçe", "Polish", "波兰语");
    if (code == "PT") return L("Portekizce", "Portuguese", "葡萄牙语");
    if (code == "SL") return L("Slovence", "Slovenian", "斯洛文尼亚语");
    if (code == "SV") return L("İsveççe", "Swedish", "瑞典语");
    return code;
}

// ═══════════════════════════════════════════════════════════════════════════
// SAYFA 4: Dil Seçimi
// ═══════════════════════════════════════════════════════════════════════════
class OcrApiSelectGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("OCR API Secimi", "OCR API Select", "OCR API 选择"), L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list  = new tsl::elm::List();

        std::vector<std::pair<OcrApi, std::string>> apis = {
            {OcrApi::OcrSpace, "OCR.space"},
            {OcrApi::GoogleVision, "Google Vision"},
            {OcrApi::OpenAiVision, "OpenAI Vision"},
            {OcrApi::MoeTranslate, "MoeTranslate Phone OCR"}
        };

        for (const auto& api : apis) {
            auto* item = new tsl::elm::ListItem(api.second);
            item->setClickListener([this, api](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    if (g_config.ocrApi != api.first) {
                        g_config.ocrApi = api.first;
                        ConfigManager::save(g_config);
                        tsl::goBack();
                    } else {
                        tsl::goBack();
                    }
                    return true;
                }
                return false;
            });
            list->addItem(item);
        }

        frame->setContent(list);
        return frame;
    }
};

class TranslateApiSelectGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Çeviri API Seçimi", "Translate API Select", "翻译 API 选择"), L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list  = new tsl::elm::List();

        std::vector<std::pair<TranslateApi, std::string>> apis = {
            {TranslateApi::MyMemory, "MyMemory"},
            {TranslateApi::DeepL, "DeepL"},
            {TranslateApi::GoogleCloud, "Google Cloud"},
            {TranslateApi::OpenAiTranslate, "OpenAI Translate"}
        };

        for (const auto& api : apis) {
            auto* item = new tsl::elm::ListItem(api.second);
            item->setClickListener([this, api](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    if (g_config.translateApi != api.first) {
                        g_config.translateApi = api.first;
                        ConfigManager::save(g_config);
                        tsl::goBack();
                    } else {
                        tsl::goBack();
                    }
                    return true;
                }
                return false;
            });
            list->addItem(item);
        }

        frame->setContent(list);
        return frame;
    }
};

// ─── 模型选择：局部翻译模型 ───────────────────────────────────────────────
// 选择某个方案会实际改写下方 OCR API / 翻译 API；三个选项对应三套已配置的 API 通道。
class LocalModelSelectGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(
            L("Yerel Çeviri Modeli", "Local Translation Model", "局部翻译模型"),
            L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list = new tsl::elm::List();

        struct Opt { int id; std::string label; };
        std::vector<Opt> opts = {
            {0, L("MoeTranslate Telefon (OCR+Çeviri)", "MoeTranslate Phone (OCR+Translate)", "MoeTranslate 手机（OCR+翻译）")},
            {1, L("OpenAI Görme + Çeviri Modeli", "OpenAI Vision + Translate Model", "OpenAI 视觉模型 + 翻译模型")},
            {2, L("Diğer OCR / Çeviri API'leri", "Other OCR / Translate APIs", "其他 OCR / 翻译 API（下方单独选）")},
        };

        for (const auto& o : opts) {
            auto* item = new tsl::elm::ListItem(o.label);
            item->setClickListener([o](u64 keys) -> bool {
                if (!(keys & HidNpadButton_A)) return false;
                if (o.id == 0) {
                    g_config.ocrApi = OcrApi::MoeTranslate;
                } else if (o.id == 1) {
                    g_config.ocrApi = OcrApi::OpenAiVision;
                    g_config.translateApi = TranslateApi::OpenAiTranslate;
                } else {
                    if (g_config.ocrApi == OcrApi::MoeTranslate || g_config.ocrApi == OcrApi::OpenAiVision)
                        g_config.ocrApi = OcrApi::OcrSpace;
                    if (g_config.translateApi == TranslateApi::OpenAiTranslate)
                        g_config.translateApi = TranslateApi::MyMemory;
                }
                ConfigManager::save(g_config);
                tsl::goBack();
                return true;
            });
            list->addItem(item);
        }

        frame->setContent(list);
        return frame;
    }
};

// ─── 模型选择：全局（全屏）翻译模型 ────────────────────────────────────────
class FullscreenModelSelectGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(
            L("Tam Ekran Çeviri Modeli", "Fullscreen Translation Model", "全局翻译模型（全屏）"),
            L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list = new tsl::elm::List();

        struct Opt { FullscreenApiSource src; std::string label; };
        std::vector<Opt> opts = {
            {FullscreenApiSource::OpenAiVision, L("OpenAI görme modeli (Görme API ayarları)", "OpenAI Vision model (uses Vision API settings)", "OpenAI 视觉模型（用视觉模型 API 配置）")},
            {FullscreenApiSource::Custom, L("Diğer arayüz (Tam ekran API ayarları)", "Other endpoint (uses Fullscreen API settings)", "其他接口（用全屏翻译 API 配置）")},
        };

        for (const auto& o : opts) {
            auto* item = new tsl::elm::ListItem(o.label);
            if (g_config.fullscreenApiSource == o.src) {
                item->setValue(L("Seçili", "Active", "当前"));
                item->setValueColor(tsl::Color(0, 15, 0, 15));
            }
            item->setClickListener([o](u64 keys) -> bool {
                if (!(keys & HidNpadButton_A)) return false;
                if (g_config.fullscreenApiSource != o.src) {
                    g_config.fullscreenApiSource = o.src;
                    ConfigManager::save(g_config);
                }
                tsl::goBack();
                return true;
            });
            list->addItem(item);
        }

        frame->setContent(list);
        return frame;
    }
};

class UiLanguageSelectGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Arayüz Dili", "UI Language", "界面语言"), L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list  = new tsl::elm::List();

        std::vector<std::string> langs = {"TR", "EN", "ZH"};

        for (const auto& langCode : langs) {
            auto* item = new tsl::elm::ListItem(getLanguageName(langCode));
            item->setClickListener([this, langCode](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    if (g_config.uiLang != langCode) {
                        g_config.uiLang = langCode;
                        ConfigManager::save(g_config);
                        reloadOverlay();
                    } else {
                        tsl::goBack();
                    }
                    return true;
                }
                return false;
            });
            list->addItem(item);
        }

        frame->setContent(list);
        return frame;
    }
};

class LanguageSelectGui : public tsl::Gui {
    bool m_isSource;
public:
    LanguageSelectGui(bool isSource) : m_isSource(isSource) {}

    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Dil Seçimi", "Select Language", "选择语言"), L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list  = new tsl::elm::List();

        std::vector<std::string> langs = {
            "TR", "EN", "JA", "KO", "ZH", "DE", "FR", "ES", "IT", "RU", 
            "BG", "CS", "DA", "NL", "FI", "EL", "HU", "PL", "PT", "SL", "SV"
        };

        for (const auto& langCode : langs) {
            auto* item = new tsl::elm::ListItem(getLanguageName(langCode));
            item->setClickListener([this, langCode](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    if (this->m_isSource) {
                        g_config.srcLang = langCode;
                    } else {
                        g_config.dstLang = langCode;
                    }
                    ConfigManager::save(g_config);
                    tsl::goBack();
                    return true;
                }
                return false;
            });
            list->addItem(item);
        }

        frame->setContent(list);
        return frame;
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// SAYFA 3: Ayarlar
// ═══════════════════════════════════════════════════════════════════════════
class HelpGui;

static void returnToFreshSettings(); // 定义在 SettingsGui 之后（swapTo<SettingsGui> 需完整类型）

// ─── overlay 内自绘屏幕键盘 ────────────────────────────────────────────────
// Tesla overlay 进程是 AppletType_None，无法拉起 swkbd 系统软键盘（swkbdShow 直接失败），
// 所以在 overlay 画布内自绘一个字符键盘，用方向键/摇杆移动 + A 输入，编辑设置里的文本项。
class TextEditGui : public tsl::Gui {
    static constexpr int ROWS = 5;
    static constexpr int COLS = 10;
    static constexpr int ACTION_COUNT = 5; // Shift / Del / Space / OK / Cancel
    static constexpr int ACTION_ROW = ROWS;

    static const char* rowChars(int r) {
        static const char* rows[ROWS] = {
            "1234567890",
            "qwertyuiop",
            "asdfghjkl-",
            "zxcvbnm._:",
            "/@+=?&%#~*",
        };
        return rows[r];
    }

    std::string* m_field = nullptr;
    std::string  m_text;
    std::string  m_title;
    bool         m_secret = false;
    bool         m_shift = false;
    int          m_row = 0;
    int          m_col = 0;

    void saveAndClose() {
        {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            *m_field = m_text;
        }
        ConfigManager::save(g_config);
        returnToFreshSettings(); // 弹掉键盘和旧设置页，回到刷新后的设置页
    }

    void drawCell(tsl::gfx::Renderer* r, s32 cx, s32 cy, s32 cw, s32 ch,
                  const std::string& label, bool selected, u32 fontSize) {
        if (selected) r->drawRect(cx + 1, cy + 1, cw - 2, ch - 2, tsl::Color(4, 13, 12, 15));
        else          r->drawRect(cx + 1, cy + 1, cw - 2, ch - 2, tsl::Color(1, 2, 3, 13));
        const auto dim = r->getTextDimensions(label, false, fontSize);
        const s32 tx = cx + (cw - dim.first) / 2;
        const s32 ty = cy + ch / 2 + (s32)fontSize / 2 - 3;
        r->drawString(label, false, tx, ty, fontSize,
                      selected ? tsl::Color(15, 15, 15, 15) : tsl::Color(13, 13, 13, 15));
    }

    void drawKeyboard(tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
        // ── 文本预览：按宽度换行，只显示最后两行（光标在末尾）──
        const s32 prevH = 82;
        r->drawRect(x + 6, y + 4, w - 12, prevH - 8, tsl::Color(1, 3, 4, 13));

        std::vector<std::string> lines;
        std::string cur;
        s32 curW = 0;
        const s32 maxW = w - 32;
        for (size_t i = 0; i < m_text.size(); ) {
            unsigned char fb = (unsigned char)m_text[i];
            size_t len = 1;
            if ((fb & 0xF0) == 0xE0) len = 3;
            else if ((fb & 0xE0) == 0xC0) len = 2;
            else if ((fb & 0xF8) == 0xF0) len = 4;
            if (i + len > m_text.size()) len = m_text.size() - i;
            std::string ch = m_text.substr(i, len);
            const s32 cw = r->getTextDimensions(ch, false, 18).first;
            if (!cur.empty() && curW + cw > maxW) {
                lines.push_back(cur);
                cur.clear();
                curW = 0;
            }
            cur += ch;
            curW += cw;
            i += len;
        }
        if (!cur.empty() || lines.empty()) lines.push_back(cur);

        const size_t first = lines.size() > 2 ? lines.size() - 2 : 0;
        s32 ly = y + 10;
        s32 lastW = 0;
        for (size_t i = first; i < lines.size(); ++i) {
            r->drawString(lines[i], false, x + 16, ly + 18, 18, tsl::Color(15, 15, 15, 15));
            lastW = r->getTextDimensions(lines[i], false, 18).first;
            ly += 25;
        }
        // 末尾光标竖线
        r->drawRect(x + 16 + lastW + 2, ly - 11, 2, 18, tsl::Color(4, 13, 12, 15));
        if (m_secret) {
            r->drawString("KEY", false, x + w - 44, y + 18, 14, tsl::Color(6, 8, 8, 15));
        }

        // ── 字符网格 10×5 ──
        const s32 gx = x + 6, gy = y + prevH + 4, gw = w - 12;
        const s32 actH = 40;
        const s32 gridH = h - prevH - 4 - actH - 8;
        const s32 cellW = gw / COLS;
        const s32 cellH = gridH / ROWS;
        for (int row = 0; row < ROWS; row++) {
            for (int col = 0; col < COLS; col++) {
                char ch = rowChars(row)[col];
                if (m_shift && ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                std::string label(1, ch);
                drawCell(r, gx + col * cellW, gy + row * cellH, cellW, cellH, label,
                         m_row == row && m_col == col, 22);
            }
        }

        // ── 底部动作行：Shift / Del / Space / OK / Cancel ──
        const s32 ay = gy + cellH * ROWS + 4;
        const s32 aw = gw / ACTION_COUNT;
        std::string acts[ACTION_COUNT] = {
            m_shift ? "SHIFT" : L("Shift", "Shift", "大写"),
            L("删除", "Del", "删除"),
            L("空格", "Space", "空格"),
            L("完成", "OK", "完成"),
            L("取消", "Cancel", "取消"),
        };
        for (int i = 0; i < ACTION_COUNT; i++) {
            drawCell(r, gx + i * aw, ay, aw, actH, acts[i], m_row == ACTION_ROW && m_col == i, 16);
        }
    }

public:
    TextEditGui(std::string* field, const std::string& title, bool secret)
        : m_field(field), m_title(title), m_secret(secret) {
        if (field) m_text = *field;
    }

    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(m_title.c_str(),
            L("[A] 输入  [X] 删除  [Y] 空格  [+] 完成  [B] 取消",
              "[A] Type  [X] Delete  [Y] Space  [+] Done  [B] Cancel",
              "[A] 输入  [X] 删除  [Y] 空格  [+] 完成  [B] 取消"));
        auto* drawer = new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            this->drawKeyboard(r, x, y, w, h);
        });
        frame->setContent(drawer);
        return frame;
    }

    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        const int cols = (m_row == ACTION_ROW) ? ACTION_COUNT : COLS;

        if (keysDown & HidNpadButton_Up) {
            if (m_row > 0) {
                --m_row;
                if (m_col >= ((m_row == ACTION_ROW) ? ACTION_COUNT : COLS)) {
                    m_col = ((m_row == ACTION_ROW) ? ACTION_COUNT : COLS) - 1;
                }
            }
            return true;
        }
        if (keysDown & HidNpadButton_Down) {
            if (m_row < ACTION_ROW) {
                ++m_row;
                if (m_col >= ((m_row == ACTION_ROW) ? ACTION_COUNT : COLS)) {
                    m_col = ((m_row == ACTION_ROW) ? ACTION_COUNT : COLS) - 1;
                }
            }
            return true;
        }
        if (keysDown & HidNpadButton_Left)  { m_col = (m_col + cols - 1) % cols; return true; }
        if (keysDown & HidNpadButton_Right) { m_col = (m_col + 1) % cols; return true; }

        // 快捷：X 删除、Y 空格、+ 完成、B 取消
        if (keysDown & HidNpadButton_X) {
            if (!m_text.empty()) m_text.pop_back();
            return true;
        }
        if (keysDown & HidNpadButton_Y) { m_text.push_back(' '); return true; }
        if (keysDown & HidNpadButton_Plus) { saveAndClose(); return true; }
        if (keysDown & HidNpadButton_B) { tsl::goBack(); return true; }

        if (keysDown & HidNpadButton_A) {
            if (m_row == ACTION_ROW) {
                switch (m_col) {
                    case 0: m_shift = !m_shift; break;
                    case 1: if (!m_text.empty()) m_text.pop_back(); break;
                    case 2: m_text.push_back(' '); break;
                    case 3: saveAndClose(); break;
                    default: tsl::goBack(); break;
                }
            } else {
                char ch = rowChars(m_row)[m_col];
                if (m_shift && ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                m_text.push_back(ch);
            }
            return true;
        }
        return false;
    }
};

// 给设置页文本项绑定：按 A 打开 overlay 内自绘屏幕键盘编辑 field，完成后存盘并回到刷新后的设置页。
// secret=true：只显示 已设置/未设置（API Key）；否则直接显示内容（Base URL / 模型名）。
static void bindEditableTextItem(tsl::elm::ListItem* item, std::string* field, const char* title, bool secret) {
    item->setClickListener([field, title, secret](u64 keys) -> bool {
        if (!(keys & HidNpadButton_A)) return false;
        tsl::changeTo<TextEditGui>(field, std::string(title), secret);
        return true;
    });
}

// 退出自动翻译组合键：只允许常规按键（不含摇杆方向伪按键，避免误触）
static constexpr u64 kExitComboMask =
    HidNpadButton_A | HidNpadButton_B | HidNpadButton_X | HidNpadButton_Y |
    HidNpadButton_StickL | HidNpadButton_StickR |
    HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR |
    HidNpadButton_Plus | HidNpadButton_Minus |
    HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right;

static std::string comboName(u64 mask) {
    struct KeyName { u64 bit; const char* name; };
    static const KeyName kKeys[] = {
        {HidNpadButton_Minus, "-"}, {HidNpadButton_Plus, "+"},
        {HidNpadButton_ZL, "ZL"}, {HidNpadButton_ZR, "ZR"},
        {HidNpadButton_L, "L"}, {HidNpadButton_R, "R"},
        {HidNpadButton_A, "A"}, {HidNpadButton_B, "B"},
        {HidNpadButton_X, "X"}, {HidNpadButton_Y, "Y"},
        {HidNpadButton_StickL, "L3"}, {HidNpadButton_StickR, "R3"},
        {HidNpadButton_Up, "Up"}, {HidNpadButton_Down, "Down"},
        {HidNpadButton_Left, "Left"}, {HidNpadButton_Right, "Right"},
    };
    std::string out;
    for (const auto& k : kKeys) {
        if (mask & k.bit) { if (!out.empty()) out += " + "; out += k.name; }
    }
    if (!out.empty()) return out;
    char buf[24];
    snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)mask);
    return buf;
}

class SettingsGui;
class ComboCaptureGui;
static void openComboCaptureGui(int target);

// 组合键录制页：同时按住想要的按键，全部松开后保存；单按 B 取消
class ComboCaptureGui : public tsl::Gui {
    u64  m_acc = 0;
    bool m_armed = false;
    bool m_holding = false;
    bool m_oldOverride = false;
    int  m_target = 0;   // 0=exit combo, 1=HUD->fullscreen, 2=fullscreen->HUD
    tsl::elm::ListItem* m_item = nullptr;
public:
    explicit ComboCaptureGui(int target = 0) : m_target(target) {
        m_oldOverride = tsl::overrideBackButton;
        tsl::overrideBackButton = true; // B 也可能是组合键的一部分，先不让 libtesla 自动返回
    }
    ~ComboCaptureGui() { tsl::overrideBackButton = m_oldOverride; }

    tsl::elm::Element* createUI() override {
        std::string title = (m_target == 1) ? L("Otomatik -> Tam Ekran", "Auto -> Fullscreen", "自动翻译 → 全屏翻译 组合键")
                          : (m_target == 2) ? L("Tam Ekran -> Otomatik", "Fullscreen -> Auto", "全屏翻译 → 自动翻译 组合键")
                                            : L("Çıkış Kombinasyonu", "Exit Combo", "退出组合键");
        auto* frame = new tsl::elm::OverlayFrame("TranslateNX", title);
        auto* list = new tsl::elm::List();
        m_item = new tsl::elm::ListItem(L("Yeni kombinasyon", "New combo", "按下想用的组合键"));
        m_item->setValue(comboName(m_acc));
        list->addItem(m_item);
        list->addItem(new tsl::elm::ListItem(
            L("2+ tuşa birlikte basın, bırakınca kaydedilir",
              "Hold 2+ buttons together; saves on release",
              "同时按住 2 个以上按键，全部松开后自动保存")));
        list->addItem(new tsl::elm::ListItem(L("Tek başına B = iptal", "B alone = cancel", "单按 B 取消")));
        frame->setContent(list);
        return frame;
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        const u64 down = keysDown & kExitComboMask;
        const u64 held = keysHeld & kExitComboMask;
        if (!m_armed) {
            // 等打开本页时按下的 A 先松开，避免把 A 录进组合键
            if (held == 0 && down == 0) m_armed = true;
            return true;
        }
        if (held != 0) {
            m_holding = true;
            if ((held & ~m_acc) != 0) {
                m_acc |= held;
                if (m_item) m_item->setValue(comboName(m_acc));
            }
            return true;
        }
        if (m_holding) {
            m_holding = false;
            if (m_acc == HidNpadButton_B) { tsl::goBack(); return true; }
            if (m_acc != 0) {
                if (m_target == 1) {
                    g_config.hudSwitchCombo = m_acc;
                    diagLog("hud switch combo set=%s mask=0x%llx", comboName(m_acc).c_str(), (unsigned long long)m_acc);
                } else if (m_target == 2) {
                    g_config.fullscreenSwitchCombo = m_acc;
                    diagLog("fullscreen switch combo set=%s mask=0x%llx", comboName(m_acc).c_str(), (unsigned long long)m_acc);
                } else {
                    g_config.hudExitCombo = m_acc;
                    diagLog("hud exit combo set=%s mask=0x%llx", comboName(m_acc).c_str(), (unsigned long long)m_acc);
                }
                ConfigManager::save(g_config);
            }
            // 必须 goBack（弹栈）而不是再 push 一个 SettingsGui：否则本页留在栈里，overrideBackButton
            // 一直是 true，回到设置页后 B 键就彻底失灵了。
            tsl::goBack();
            return true;
        }
        return true;
    }
};

// ===== Pre-translate library switching + online download =====
static void applyPretranslatePath(const std::string& path) {
    g_config.pretranslatePath = path;
    g_config.pretranslateEnabled = true;
    ConfigManager::save(g_config);
    PreTranslate::clearCache();
    diagLog("pretranslate path set=%.100s", path.c_str());
}

static std::string fileSizeLabel(long long bytes) {
    char buf[32];
    if (bytes >= 1024LL * 1024LL) snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024) snprintf(buf, sizeof(buf), "%lld KB", (long long)(bytes / 1024));
    else snprintf(buf, sizeof(buf), "%lld B", (long long)bytes);
    return buf;
}

static bool suffixLibFile(const std::string& s) {
    auto ends = [&](const char* suf) {
        size_t n = strlen(suf);
        if (s.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (tolower((unsigned char)s[s.size() - n + i]) != tolower((unsigned char)suf[i])) return false;
        }
        return true;
    };
    return ends(".json") || ends(".tsv") || ends(".txt");
}

class PreTranslateLibSelectGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        const std::string libDir = "sdmc:/switch/TranslateNX/pretranslate";
        auto* frame = new tsl::elm::OverlayFrame(L("Pre-translate Library", "Pre-translate Library", "预翻译库"), L("[B] Geri", "[B] Back", "[B] Back"));
        auto* list = new tsl::elm::List();

        auto* allItem = new tsl::elm::ListItem(L("All (folder)", "All (folder)", "目录内全部库"));
        allItem->setValue(g_config.pretranslatePath == libDir ? "ACTIVE" : "");
        allItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                applyPretranslatePath("sdmc:/switch/TranslateNX/pretranslate");
                tsl::goBack();
                return true;
            }
            return false;
        });
        list->addItem(allItem);

        std::vector<std::pair<std::string, long long>> files;
        if (DIR* d = opendir(libDir.c_str())) {
            while (struct dirent* e = readdir(d)) {
                std::string name = e->d_name;
                if (name.empty() || name[0] == '.' || name[0] == '_') continue;
                if (!suffixLibFile(name)) continue;
                struct stat st{};
                std::string full = libDir + "/" + name;
                long long sz = (stat(full.c_str(), &st) == 0) ? (long long)st.st_size : 0;
                files.emplace_back(name, sz);
            }
            closedir(d);
        }
        std::sort(files.begin(), files.end());
        if (files.empty()) {
            auto* empty = new tsl::elm::ListItem("---");
            empty->setValue("---");
            list->addItem(empty);
        }
        int idx = 0;
        for (const auto& f : files) {
            if (++idx > 30) break;
            const std::string full = libDir + "/" + f.first;
            auto* item = new tsl::elm::ListItem(f.first);
            std::string val = fileSizeLabel(f.second);
            if (g_config.pretranslatePath == full) val += " *";
            item->setValue(val);
            item->setClickListener([full](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    applyPretranslatePath(full);
                    tsl::goBack();
                    return true;
                }
                return false;
            });
            list->addItem(item);
        }
        frame->setContent(list);
        return frame;
    }
};

static std::vector<PreTranslateGameInfo> s_ptGames;
static bool s_ptCatalogLoaded = false;
static std::string s_ptQuery;
static std::string s_ptDownloadName;
static std::string s_ptDownloadUrl;
static void ptSearchGame();

class PreTranslateDownloadGui : public tsl::Gui {
    std::string m_name;
    std::string m_url;
    int m_phase = 0;
    bool m_ok = false;
    std::string m_msg;

    void draw(tsl::gfx::Renderer* r) {
        r->clearScreen();
        r->drawRect(0, 0, 1280, 720, tsl::Color(0, 0, 0, 14));
        r->drawString("Online Pre-translate Download", false, 70, 70, 28, tsl::Color(15, 15, 15, 15));
        auto lines = wrapToWidth(r, m_name, 22, 1120);
        s32 y = 130;
        for (size_t i = 0; i < lines.size() && i < 2; ++i) {
            r->drawString(lines[i], false, 70, y, 22, tsl::Color(15, 15, 15, 15));
            y += 30;
        }
        y += 20;
        if (m_phase < 2) {
            r->drawString("Downloading and converting... please wait", false, 70, y, 22, tsl::Color(15, 13, 3, 15));
        } else {
            r->drawString(m_ok ? "OK" : "FAILED", false, 70, y, 24,
                          m_ok ? tsl::Color(3, 15, 5, 15) : tsl::Color(15, 5, 5, 15));
            y += 40;
            auto ml = wrapToWidth(r, m_msg, 20, 1120);
            for (size_t i = 0; i < ml.size() && i < 6; ++i) {
                r->drawString(ml[i], false, 70, y, 20, tsl::Color(15, 15, 15, 15));
                y += 28;
            }
        }
        r->drawString("[B] Back", false, 70, 690, 18, tsl::Color(11, 11, 11, 15));
    }

public:
    PreTranslateDownloadGui() {
        m_name = s_ptDownloadName;
        m_url = s_ptDownloadUrl;
    }
    tsl::elm::Element* createUI() override {
        auto* drawer = new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32, s32, s32, s32) { draw(r); });
        drawer->setBoundaries(0, 0, 1280, 720);
        tsl::requestFrameSkip.store(false, std::memory_order_release);
        return drawer;
    }
    void update() override {
        if (m_phase == 0) {
            m_phase = 1;
            tsl::requestFrameSkip.store(false, std::memory_order_release);
            return;
        }
        if (m_phase == 1) {
            PreTranslateGameInfo g;
            g.name = m_name;
            g.url = m_url;
            std::string outPath, err;
            bool ok = PreTranslateOnline::downloadAndInstall(g, "sdmc:/switch/TranslateNX/pretranslate", outPath, err);
            m_ok = ok;
            if (ok) {
                m_msg = std::string("Library installed: ") + outPath;
                applyPretranslatePath(outPath);
            } else {
                m_msg = err;
                diagLog("pretranslate download FAILED %.100s", err.c_str());
            }
            m_phase = 2;
            tsl::requestFrameSkip.store(false, std::memory_order_release);
            return;
        }
        tsl::requestFrameSkip.store(true, std::memory_order_release);
    }
    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (keysDown & HidNpadButton_B) {
            if (m_phase >= 2) tsl::goBack();
            return true;
        }
        return true;
    }
};

class PreTranslateOnlineGui : public tsl::Gui {
    std::string m_error;

public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Online Pre-translate", "Online Pre-translate", "在线预翻译库"), L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list = new tsl::elm::List();

        if (!s_ptCatalogLoaded) {
            std::string err;
            bool ok = PreTranslateOnline::loadCatalog(s_ptGames, err, false);
            s_ptCatalogLoaded = ok;
            if (!ok) {
                m_error = err;
                diagLog("pretranslate catalog load FAILED %.100s", err.c_str());
            } else {
                diagLog("pretranslate catalog loaded games=%zu", s_ptGames.size());
            }
        }

        auto* searchItem = new tsl::elm::ListItem(L("Search...", "Search...", "搜索游戏…"));
        searchItem->setValue(s_ptQuery.empty() ? "ALL" : s_ptQuery);
        searchItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) { ptSearchGame(); return true; }
            return false;
        });
        list->addItem(searchItem);

        if (!m_error.empty()) {
            auto* ei = new tsl::elm::ListItem(L("Catalog failed", "Catalog failed", "目录加载失败"));
            ei->setValue(m_error.substr(0, 60));
            list->addItem(ei);
            frame->setContent(list);
            return frame;
        }

        std::string kw = s_ptQuery;
        for (auto& c : kw) c = (char)tolower((unsigned char)c);
        size_t shown = 0;
        for (const auto& g : s_ptGames) {
            if (!kw.empty()) {
                std::string hay = g.name + " " + g.platform;
                for (auto& c : hay) c = (char)tolower((unsigned char)c);
                if (hay.find(kw) == std::string::npos) continue;
            }
            if (shown >= 80) break;
            ++shown;
            auto* item = new tsl::elm::ListItem(g.name);
            item->setValue(g.platform + "  " + g.transDate);
            std::string nm = g.name, url = g.url;
            item->setClickListener([nm, url](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    s_ptDownloadName = nm;
                    s_ptDownloadUrl = url;
                    tsl::changeTo<PreTranslateDownloadGui>();
                    return true;
                }
                return false;
            });
            list->addItem(item);
        }
        if (shown == 0) {
            auto* ni = new tsl::elm::ListItem(L("No results", "No results", "没有匹配结果"));
            ni->setValue("Search again");
            list->addItem(ni);
        }
        frame->setContent(list);
        return frame;
    }
};

static void ptSearchGame() {
    std::string q = s_ptQuery;
    if (ConfigManager::promptKeyboard(L("Search game", "Search game", "搜索游戏").c_str(), q)) {
        s_ptQuery = q;
        tsl::changeTo<PreTranslateOnlineGui>();
    }
}

class SettingsGui : public tsl::Gui {
    tsl::elm::ListItem* m_ocrApiItem = nullptr;
    tsl::elm::ListItem* m_transApiItem = nullptr;
    tsl::elm::ListItem* m_srcItem = nullptr;
    tsl::elm::ListItem* m_dstItem = nullptr;
    tsl::elm::ListItem* m_uiLangItem = nullptr;
    tsl::elm::ListItem* m_exitComboItem = nullptr;
    tsl::elm::ListItem* m_hudSwitchItem = nullptr;
    tsl::elm::ListItem* m_fsSwitchItem = nullptr;
    tsl::elm::ListItem* m_localModelItem = nullptr;
    tsl::elm::ListItem* m_fullscreenModelItem = nullptr;
    tsl::elm::ListItem* m_ptEnabledItem = nullptr;
    tsl::elm::ListItem* m_ptOcrModeItem = nullptr;
    tsl::elm::ListItem* m_ptLibItem = nullptr;

    void update() override {
        if (m_srcItem) m_srcItem->setValue(getLanguageName(g_config.srcLang));
        if (m_dstItem) m_dstItem->setValue(getLanguageName(g_config.dstLang));
        if (m_uiLangItem) m_uiLangItem->setValue(getLanguageName(g_config.uiLang));
        if (m_exitComboItem) m_exitComboItem->setValue(comboName(g_config.hudExitCombo));
        if (m_hudSwitchItem) m_hudSwitchItem->setValue(comboName(g_config.hudSwitchCombo));
        if (m_fsSwitchItem) m_fsSwitchItem->setValue(comboName(g_config.fullscreenSwitchCombo));
        if (m_localModelItem) {
            if (g_config.ocrApi == OcrApi::MoeTranslate) {
                m_localModelItem->setValue(L("MoeTranslate 手机", "MoeTranslate Phone", "MoeTranslate 手机"));
            } else if (g_config.ocrApi == OcrApi::OpenAiVision && g_config.translateApi == TranslateApi::OpenAiTranslate) {
                m_localModelItem->setValue(L("OpenAI 视觉+翻译", "OpenAI Vision+Translate", "OpenAI 视觉+翻译"));
            } else {
                m_localModelItem->setValue(L("其他 OCR/翻译 API", "Other OCR/Trans APIs", "其他 OCR/翻译 API"));
            }
        }
        if (m_fullscreenModelItem) {
            if (g_config.fullscreenApiSource == FullscreenApiSource::OpenAiVision)
                m_fullscreenModelItem->setValue(L("OpenAI 视觉模型", "OpenAI Vision", "OpenAI 视觉模型"));
            else
                m_fullscreenModelItem->setValue(L("其他接口（自定义）", "Other endpoint", "其他接口（自定义）"));
        }
        if (m_ptLibItem) {
            std::string p = g_config.pretranslatePath;
            size_t sl = p.find_last_of('/');
            std::string nm = (sl == std::string::npos) ? p : p.substr(sl + 1);
            if (nm.empty()) nm = "ALL";
            m_ptLibItem->setValue(nm);
        }
        if (m_ptEnabledItem) {
            m_ptEnabledItem->setValue(g_config.pretranslateEnabled ? L("Açık", "On", "开") : L("Kapalı", "Off", "关"));
        }
        if (m_ptOcrModeItem) {
            m_ptOcrModeItem->setValue(g_config.fullscreenOcrMode
                ? L("OCR + Ön Çeviri", "OCR + Pretranslate", "OCR分块+预翻译")
                : L("Görme Modeli", "Vision direct", "视觉模型直译"));
        }
        
        if (m_ocrApiItem) {
            if (g_config.ocrApi == OcrApi::GoogleVision) m_ocrApiItem->setValue("Google Vision");
            else if (g_config.ocrApi == OcrApi::OpenAiVision) m_ocrApiItem->setValue("OpenAI Vision");
            else if (g_config.ocrApi == OcrApi::MoeTranslate) m_ocrApiItem->setValue("MoeTranslate Phone");
            else m_ocrApiItem->setValue("OCR.space");
        }
        if (m_transApiItem) {
            if (g_config.translateApi == TranslateApi::DeepL) m_transApiItem->setValue("DeepL");
            else if (g_config.translateApi == TranslateApi::GoogleCloud) m_transApiItem->setValue("Google Cloud");
            else if (g_config.translateApi == TranslateApi::OpenAiTranslate) m_transApiItem->setValue("OpenAI Translate");
            else m_transApiItem->setValue("MyMemory");
        }
    }

public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Ayarlar", "Settings", "设置"), L("[B] Geri", "[B] Back", "[B] 返回"));
        auto* list  = new tsl::elm::List();

        // ── 模型选择：局部翻译模型 / 全局翻译模型（先配置下方 API，再在这里切换）──
        list->addItem(new tsl::elm::CategoryHeader(L("MODEL SEÇİMİ", "MODEL SELECTION", "模型选择")));

        m_localModelItem = new tsl::elm::ListItem(L("Yerel Çeviri Modeli", "Local Translation Model", "局部翻译模型"));
        m_localModelItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<LocalModelSelectGui>();
                return true;
            }
            return false;
        });
        list->addItem(m_localModelItem);

        m_fullscreenModelItem = new tsl::elm::ListItem(L("Tam Ekran Çeviri Modeli", "Fullscreen Translation Model", "全局翻译模型（全屏）"));
        m_fullscreenModelItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<FullscreenModelSelectGui>();
                return true;
            }
            return false;
        });
        list->addItem(m_fullscreenModelItem);

        m_ptEnabledItem = new tsl::elm::ListItem(L("Ön Çeviri (Yerel Kütüphane)", "Pre-translation (local library)", "内置预翻译（本地译文库）"));
        m_ptEnabledItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                g_config.pretranslateEnabled = !g_config.pretranslateEnabled;
                ConfigManager::save(g_config);
                return true;
            }
            return false;
        });
        list->addItem(m_ptEnabledItem);

        m_ptOcrModeItem = new tsl::elm::ListItem(L("Tam Ekran Yöntemi", "Fullscreen Method", "全屏翻译方式"));
        m_ptOcrModeItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                g_config.fullscreenOcrMode = !g_config.fullscreenOcrMode;
                ConfigManager::save(g_config);
                return true;
            }
            return false;
        });
        list->addItem(m_ptOcrModeItem);

        auto* ptPathItem = new tsl::elm::ListItem(L("Ön Çeviri Yolu", "Pre-translate Path", "预翻译库路径"));
        ptPathItem->setValue(g_config.pretranslatePath.empty() ? "-" : g_config.pretranslatePath);
        bindEditableTextItem(ptPathItem, &g_config.pretranslatePath, "Pre-translate path", false);
        list->addItem(ptPathItem);

        m_ptLibItem = new tsl::elm::ListItem(L("Pre-translate Library", "Pre-translate Library", "预翻译库（切换）"));
        m_ptLibItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<PreTranslateLibSelectGui>();
                return true;
            }
            return false;
        });
        list->addItem(m_ptLibItem);

        auto* ptOnlineItem = new tsl::elm::ListItem(L("Online Pre-translate Download", "Online Pre-translate Download", "在线下载预翻译库"));
        ptOnlineItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<PreTranslateOnlineGui>();
                return true;
            }
            return false;
        });
        list->addItem(ptOnlineItem);

        list->addItem(new tsl::elm::CategoryHeader(L("API AYARLARI", "API SETTINGS", "API 设置")));

        // 网页配置：显示二维码（http://<Switch IP>:8898/<token>/），手机扫码读取/修改/写回 config.ini
        auto* webCfgItem = new tsl::elm::ListItem(
            L("Web'den API Ayarları (QR)", "Configure APIs via Web (QR)", "网页配置 API（扫码）"));
        webCfgItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                relaunchSelf("--webconfig");
                return true;
            }
            return false;
        });
        list->addItem(webCfgItem);

        m_ocrApiItem = new tsl::elm::ListItem("OCR API");
        m_ocrApiItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<OcrApiSelectGui>();
                return true;
            }
            return false;
        });
        list->addItem(m_ocrApiItem);

        m_transApiItem = new tsl::elm::ListItem(L("Çeviri API", "Translate API", "翻译 API"));
        m_transApiItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<TranslateApiSelectGui>();
                return true;
            }
            return false;
        });
        list->addItem(m_transApiItem);

        list->addItem(new tsl::elm::CategoryHeader(L("DİL AYARLARI", "LANGUAGE SETTINGS", "语言设置")));

        m_srcItem = new tsl::elm::ListItem(L("Kaynak Dil", "Source Lang", "源语言"));
        m_srcItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<LanguageSelectGui>(true);
                return true;
            }
            return false;
        });
        list->addItem(m_srcItem);

        m_dstItem = new tsl::elm::ListItem(L("Hedef Dil", "Target Lang", "目标语言"));
        m_dstItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<LanguageSelectGui>(false);
                return true;
            }
            return false;
        });
        list->addItem(m_dstItem);

        m_uiLangItem = new tsl::elm::ListItem(L("Arayüz Dili", "UI Language", "界面语言"));
        m_uiLangItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<UiLanguageSelectGui>();
                return true;
            }
            return false;
        });
        list->addItem(m_uiLangItem);

        list->addItem(new tsl::elm::CategoryHeader(L("TANIMA BÖLGESİ", "OCR REGION", "识别区域")));

        auto* regionItem = new tsl::elm::ListItem(L("Tanıma Bölgesi (Yerel OCR)", "OCR Region (Local)", "识别区域（局部 OCR）"));
        regionItem->setValue(g_config.ocrRegion.enabled
            ? L("Açık (bölge seçildi)", "ON (region set)", "开 (已选区域)")
            : L("Kapalı (tam ekran)", "OFF (full screen)", "关 (全屏)"));
        regionItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                // 全屏触摸选区：重新拉起本 overlay 进入 --region 模式（1280x720 透明画布，直接盖在游戏画面上框选）
                relaunchSelf("--region");
                return true;
            }
            return false;
        });
        list->addItem(regionItem);

        list->addItem(new tsl::elm::CategoryHeader(L("HUD (OTOMATİK ÇEVİRİ)", "HUD (AUTO TRANSLATE)", "HUD（自动翻译顶栏）")));

        // 翻译显示区域：和识别区域一样支持全屏触摸框选（--displayregion）
        auto* displayRegionItem = new tsl::elm::ListItem(
            L("Çeviri Gösterim Alanı", "Translation Display Region", "翻译显示区域（框选）"));
        displayRegionItem->setValue(g_config.displayRegion.enabled
            ? L("Açık (özel kutu)", "ON (custom box)", "开 (自定义框)")
            : L("Kapalı (üst şerit)", "OFF (top bar)", "关 (顶部通栏)"));
        displayRegionItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                relaunchSelf("--displayregion");
                return true;
            }
            return false;
        });
        list->addItem(displayRegionItem);

        // 顶栏字体大小：← 减小 2，→ 增大 2（范围 14..44），立即写回 config.ini
        auto* fontItem = new tsl::elm::ListItem(L("Yazı Boyutu", "Font Size", "字体大小"));
        fontItem->setValue(std::to_string(g_config.hudFontSize));
        fontItem->setClickListener([fontItem](u64 keys) -> bool {
            if (keys & HidNpadButton_Left) {
                g_config.hudFontSize = std::max(14, g_config.hudFontSize - 2);
            } else if (keys & HidNpadButton_Right) {
                g_config.hudFontSize = std::min(44, g_config.hudFontSize + 2);
            } else {
                return false;
            }
            ConfigManager::save(g_config);
            fontItem->setValue(std::to_string(g_config.hudFontSize));
            return true; // 方向键被本项吃掉，焦点不会乱跑
        });
        list->addItem(fontItem);

        // 黑色背景框 开/关（关闭后背景完全透明）
        auto* bgItem = new tsl::elm::ListItem(L("Arka Plan Kutusu", "Background Box", "黑色背景框"));
        bgItem->setValue(g_config.hudBarBg ? L("Açık", "ON", "显示") : L("Kapalı", "OFF", "隐藏"));
        bgItem->setClickListener([bgItem](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                g_config.hudBarBg = !g_config.hudBarBg;
                ConfigManager::save(g_config);
                bgItem->setValue(g_config.hudBarBg ? L("Açık", "ON", "显示") : L("Kapalı", "OFF", "隐藏"));
                return true;
            }
            return false;
        });
        list->addItem(bgItem);

        // 文字阴影 开/关（仅黑框关掉时生效；默认关，避免白字下面叠一层黑影）
        auto* shadowItem = new tsl::elm::ListItem(L("Yazı Gölgesi", "Text Shadow", "文字阴影"));
        shadowItem->setValue(g_config.hudTextShadow ? L("Açık", "ON", "开") : L("Kapalı", "OFF", "关"));
        shadowItem->setClickListener([shadowItem](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                g_config.hudTextShadow = !g_config.hudTextShadow;
                ConfigManager::save(g_config);
                shadowItem->setValue(g_config.hudTextShadow ? L("Açık", "ON", "开") : L("Kapalı", "OFF", "关"));
                return true;
            }
            return false;
        });
        list->addItem(shadowItem);

        // 空译文保留时长：手机偶发返回空译文时，上一条译文在顶栏保留多久。
        // ← 减 1 秒，→ 加 1 秒（0..60 秒）；0 = 永不自动清空，一直显示到新译文覆盖。
        auto* graceItem = new tsl::elm::ListItem(
            L("Boş Çeviri Bekleme Süresi", "Empty Translation Grace", "空译文保留时长"));
        auto graceValue = [](int ms) -> std::string {
            if (ms == 0) return L("Sürekli göster", "Never clear", "永不自动清空");
            return std::to_string(ms / 1000) + L(" sn", " s", " 秒");
        };
        graceItem->setValue(graceValue(g_config.hudEmptyGraceMs));
        graceItem->setClickListener([graceItem, graceValue](u64 keys) -> bool {
            if (keys & HidNpadButton_Left) {
                g_config.hudEmptyGraceMs = std::max(0, g_config.hudEmptyGraceMs - 1000);
            } else if (keys & HidNpadButton_Right) {
                g_config.hudEmptyGraceMs = std::min(60000, g_config.hudEmptyGraceMs + 1000);
            } else {
                return false;
            }
            ConfigManager::save(g_config);
            graceItem->setValue(graceValue(g_config.hudEmptyGraceMs));
            return true;
        });
        list->addItem(graceItem);

        // 退出自动翻译组合键（避免与游戏常用 L/R 等按键冲突，可自行录制）
        m_exitComboItem = new tsl::elm::ListItem(
            L("Otomatik Çeviri Çıkış Tuşları", "Auto Translate Exit Combo", "退出自动翻译组合键"));
        m_exitComboItem->setValue(comboName(g_config.hudExitCombo));
        m_exitComboItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                openComboCaptureGui(0);
                return true;
            }
            return false;
        });
        list->addItem(m_exitComboItem);

        m_hudSwitchItem = new tsl::elm::ListItem(
            L("Auto -> Fullscreen Combo", "Auto -> Fullscreen Combo", "自动翻译 → 全屏翻译 组合键"));
        m_hudSwitchItem->setValue(comboName(g_config.hudSwitchCombo));
        m_hudSwitchItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                openComboCaptureGui(1);
                return true;
            }
            return false;
        });
        list->addItem(m_hudSwitchItem);

        m_fsSwitchItem = new tsl::elm::ListItem(
            L("Fullscreen -> Auto Combo", "Fullscreen -> Auto Combo", "全屏翻译 → 自动翻译 组合键"));
        m_fsSwitchItem->setValue(comboName(g_config.fullscreenSwitchCombo));
        m_fsSwitchItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                openComboCaptureGui(2);
                return true;
            }
            return false;
        });
        list->addItem(m_fsSwitchItem);

        list->addItem(new tsl::elm::CategoryHeader(L("OCR API ANAHTARLARI", "OCR API KEYS", "OCR API 密钥")));

        auto* editOcrItem = new tsl::elm::ListItem("OCR.space API Key");
        editOcrItem->setValue(g_config.ocrApiKey.empty() ? L("Pasif", "None", "未设置") : L("Aktif", "Set", "已设置"));
        editOcrItem->setValueColor(g_config.ocrApiKey.empty() ? tsl::Color(15, 0, 0, 15) : tsl::Color(0, 15, 0, 15));
        bindEditableTextItem(editOcrItem, &g_config.ocrApiKey, "OCR.space API Key", true);
        list->addItem(editOcrItem);

        auto* editVisItem = new tsl::elm::ListItem("Google Vision API Key");
        editVisItem->setValue(g_config.visionApiKey.empty() ? L("Pasif", "None", "未设置") : L("Aktif", "Set", "已设置"));
        editVisItem->setValueColor(g_config.visionApiKey.empty() ? tsl::Color(15, 0, 0, 15) : tsl::Color(0, 15, 0, 15));
        bindEditableTextItem(editVisItem, &g_config.visionApiKey, "Google Vision API Key", true);
        list->addItem(editVisItem);

        auto* moeUrlItem = new tsl::elm::ListItem(L("MoeTranslate 手机地址", "MoeTranslate Phone URL", "MoeTranslate 手机地址"));
        moeUrlItem->setValue(g_config.moeOcrBaseUrl.empty() ? L("未设置", "Not set", "未设置") : g_config.moeOcrBaseUrl);
        bindEditableTextItem(moeUrlItem, &g_config.moeOcrBaseUrl, "MoeTranslate URL", false);
        list->addItem(moeUrlItem);

        list->addItem(new tsl::elm::CategoryHeader(L("ÇEVİRİ API ANAHTARLARI", "TRANSLATE API KEYS", "翻译 API 密钥")));

        auto* editDeeplItem = new tsl::elm::ListItem("DeepL API Key");
        editDeeplItem->setValue(g_config.deeplApiKey.empty() ? L("Pasif", "None", "未设置") : L("Aktif", "Set", "已设置"));
        editDeeplItem->setValueColor(g_config.deeplApiKey.empty() ? tsl::Color(15, 0, 0, 15) : tsl::Color(0, 15, 0, 15));
        bindEditableTextItem(editDeeplItem, &g_config.deeplApiKey, "DeepL API Key", true);
        list->addItem(editDeeplItem);

        auto* editGoogleTransItem = new tsl::elm::ListItem("Google Cloud API Key");
        editGoogleTransItem->setValue(g_config.googleTransApiKey.empty() ? L("Pasif", "None", "未设置") : L("Aktif", "Set", "已设置"));
        editGoogleTransItem->setValueColor(g_config.googleTransApiKey.empty() ? tsl::Color(15, 0, 0, 15) : tsl::Color(0, 15, 0, 15));
        bindEditableTextItem(editGoogleTransItem, &g_config.googleTransApiKey, "Google Cloud API Key", true);
        list->addItem(editGoogleTransItem);

        list->addItem(new tsl::elm::CategoryHeader(L("OPENAI (ÖZEL MODEL)", "OPENAI (CUSTOM MODEL)", "OPENAI（自定义模型）")));

        list->addItem(new tsl::elm::CategoryHeader(L("GÖRME (OCR / OPENAI GÖRME)", "VISION (OCR / OPENAI VISION)", "视觉模型（OCR / OpenAI 视觉）")));

        auto* oaiVisKey = new tsl::elm::ListItem(L("Vision API Key", "Vision API Key", "视觉 API Key"));
        bool visOk = !g_config.openaiVisionApiKey.empty() && !g_config.openaiVisionBaseUrl.empty();
        oaiVisKey->setValue(visOk ? L("Aktif", "Set", "已设置") : L("Pasif", "None", "未设置"));
        oaiVisKey->setValueColor(visOk ? tsl::Color(0, 15, 0, 15) : tsl::Color(15, 0, 0, 15));
        bindEditableTextItem(oaiVisKey, &g_config.openaiVisionApiKey, "Vision API Key", true);
        list->addItem(oaiVisKey);

        auto* oaiVisUrl = new tsl::elm::ListItem(L("Vision Base URL", "Vision Base URL", "视觉接口地址"));
        oaiVisUrl->setValue(g_config.openaiVisionBaseUrl.empty() ? L("Boş", "Empty", "空") : g_config.openaiVisionBaseUrl);
        bindEditableTextItem(oaiVisUrl, &g_config.openaiVisionBaseUrl, "Vision Base URL", false);
        list->addItem(oaiVisUrl);

        auto* oaiVis = new tsl::elm::ListItem(L("Vision Model", "Vision Model", "视觉模型名"));
        oaiVis->setValue(g_config.openaiModel.empty() ? L("Boş", "Empty", "空") : g_config.openaiModel);
        bindEditableTextItem(oaiVis, &g_config.openaiModel, "Vision Model", false);
        list->addItem(oaiVis);

        list->addItem(new tsl::elm::CategoryHeader(L("ÇEVİRİ", "TRANSLATE", "翻译模型")));

        auto* oaiTransKey = new tsl::elm::ListItem(L("Translate API Key", "Translate API Key", "翻译 API Key"));
        bool transOk = !g_config.openaiTransApiKey.empty() && !g_config.openaiTransBaseUrl.empty();
        oaiTransKey->setValue(transOk ? L("Aktif", "Set", "已设置") : L("Pasif", "None", "未设置"));
        oaiTransKey->setValueColor(transOk ? tsl::Color(0, 15, 0, 15) : tsl::Color(15, 0, 0, 15));
        bindEditableTextItem(oaiTransKey, &g_config.openaiTransApiKey, "Translate API Key", true);
        list->addItem(oaiTransKey);

        auto* oaiTransUrl = new tsl::elm::ListItem(L("Translate Base URL", "Translate Base URL", "翻译接口地址"));
        oaiTransUrl->setValue(g_config.openaiTransBaseUrl.empty() ? L("Boş", "Empty", "空") : g_config.openaiTransBaseUrl);
        bindEditableTextItem(oaiTransUrl, &g_config.openaiTransBaseUrl, "Translate Base URL", false);
        list->addItem(oaiTransUrl);

        auto* oaiTrans = new tsl::elm::ListItem(L("Translate Model", "Translate Model", "翻译模型名"));
        oaiTrans->setValue(g_config.openaiTransModel.empty() ? L("Boş", "Empty", "空") : g_config.openaiTransModel);
        bindEditableTextItem(oaiTrans, &g_config.openaiTransModel, "Translate Model", false);
        list->addItem(oaiTrans);

        // ── 全屏翻译“其他接口”独立 API（全局模型选择“其他接口”时使用）──
        list->addItem(new tsl::elm::CategoryHeader(
            L("TAM EKRAN ÇEVİRİ (DİĞER ARAYÜZ)", "FULLSCREEN TRANSLATE (OTHER ENDPOINT)", "全屏翻译（其他接口 / 自定义 API）")));

        auto* fsKey = new tsl::elm::ListItem(L("Fullscreen API Key", "Fullscreen API Key", "全屏翻译 API Key"));
        bool fsOk = !g_config.fullscreenApiKey.empty() && !g_config.fullscreenBaseUrl.empty();
        fsKey->setValue(fsOk ? L("Aktif", "Set", "已设置") : L("Pasif", "None", "未设置"));
        fsKey->setValueColor(fsOk ? tsl::Color(0, 15, 0, 15) : tsl::Color(15, 0, 0, 15));
        bindEditableTextItem(fsKey, &g_config.fullscreenApiKey, "Fullscreen API Key", true);
        list->addItem(fsKey);

        auto* fsUrl = new tsl::elm::ListItem(L("Fullscreen Base URL", "Fullscreen Base URL", "全屏翻译接口地址"));
        fsUrl->setValue(g_config.fullscreenBaseUrl.empty() ? L("Boş", "Empty", "空") : g_config.fullscreenBaseUrl);
        bindEditableTextItem(fsUrl, &g_config.fullscreenBaseUrl, "Fullscreen Base URL", false);
        list->addItem(fsUrl);

        auto* fsModel = new tsl::elm::ListItem(L("Fullscreen Model", "Fullscreen Model", "全屏翻译模型名"));
        fsModel->setValue(g_config.fullscreenModel.empty() ? L("Boş", "Empty", "空") : g_config.fullscreenModel);
        bindEditableTextItem(fsModel, &g_config.fullscreenModel, "Fullscreen Model", false);
        list->addItem(fsModel);

        // 全屏浅黑遮罩浓度：0..12（RGBA4444 alpha），← 变浅，→ 变深
        auto* fsDim = new tsl::elm::ListItem(L("Tam Ekran Karartma", "Fullscreen Dim", "全屏遮罩深浅"));
        auto dimValue = [](int v) -> std::string {
            if (v <= 0) return L("Kapalı", "OFF", "关闭");
            return std::to_string(v) + "/12";
        };
        fsDim->setValue(dimValue(g_config.fullscreenDim));
        fsDim->setClickListener([fsDim, dimValue](u64 keys) -> bool {
            if (keys & HidNpadButton_Left) {
                g_config.fullscreenDim = std::max(0, g_config.fullscreenDim - 1);
            } else if (keys & HidNpadButton_Right) {
                g_config.fullscreenDim = std::min(12, g_config.fullscreenDim + 1);
            } else {
                return false;
            }
            ConfigManager::save(g_config);
            fsDim->setValue(dimValue(g_config.fullscreenDim));
            return true;
        });
        list->addItem(fsDim);

        auto* fsAuto = new tsl::elm::ListItem(
            L("Tam Ekran Otomatik Yenile", "Fullscreen Auto Refresh", "全屏自动刷新"));
        fsAuto->setValue(g_config.fullscreenAutoRefresh ? L("Açık", "ON", "开") : L("Kapalı", "OFF", "关"));
        fsAuto->setClickListener([fsAuto](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                g_config.fullscreenAutoRefresh = !g_config.fullscreenAutoRefresh;
                ConfigManager::save(g_config);
                fsAuto->setValue(g_config.fullscreenAutoRefresh ? L("Açık", "ON", "开") : L("Kapalı", "OFF", "关"));
                return true;
            }
            return false;
        });
        list->addItem(fsAuto);

        frame->setContent(list);
        return frame;
    }
};

// 自绘键盘完成后：弹掉键盘 + 旧设置页（2 层），压入按最新配置重建的设置页
static void returnToFreshSettings() {
    tsl::swapTo<SettingsGui>(SwapDepth(2));
}

// ═══════════════════════════════════════════════════════════════════════════
// DÜZ METİN VE KAYDIRMA (SCROLL) SİSTEMİ
// ═══════════════════════════════════════════════════════════════════════════
std::vector<std::string> splitTextGlobal(const std::string& text, size_t maxLen) {
    std::vector<std::string> lines;
    std::string currentLine;
    std::string word;
    for (char c : text) {
        if (c == ' ' || c == '\n') {
            if (!currentLine.empty() && currentLine.length() + word.length() + 1 > maxLen) {
                lines.push_back(currentLine);
                currentLine = word;
            } else {
                if (!currentLine.empty()) currentLine += " ";
                currentLine += word;
            }
            word.clear();
            if (c == '\n') {
                lines.push_back(currentLine);
                currentLine.clear();
            }
        } else {
            word += c;
        }
    }
    if (!word.empty()) {
        if (!currentLine.empty() && currentLine.length() + word.length() + 1 > maxLen) {
            lines.push_back(currentLine);
            lines.push_back(word);
        } else {
            if (!currentLine.empty()) currentLine += " ";
            currentLine += word;
            lines.push_back(currentLine);
        }
    } else if (!currentLine.empty()) {
        lines.push_back(currentLine);
    }
    return lines;
}

class ScrollText : public tsl::elm::Element {
    std::vector<std::pair<std::string, tsl::Color>> m_lines;
    u16 m_fontSize;
    float m_scrollY = 0;
    float m_maxScrollY = 0;
    
public:
    ScrollText(u16 fontSize) : m_fontSize(fontSize) {}

    void addText(const std::string& text, tsl::Color color, size_t maxLen) {
        auto splitted = splitTextGlobal(text, maxLen);
        for (const auto& s : splitted) {
            m_lines.push_back({s, color});
        }
    }

    void addEmptyLine() {
        m_lines.push_back({"", tsl::Color(0,0,0,0)});
    }

    void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
        this->setBoundaries(parentX, parentY, parentWidth, parentHeight);
        
        // Tesla overlay içerik alanı (header 97 px, footer 73 px)
        s32 contentHeight = 550; // 720 - 97 - 73
        m_maxScrollY = (s32)(m_lines.size() * (m_fontSize + 10)) - contentHeight;
        if (m_maxScrollY < 0) m_maxScrollY = 0;
    }

    void draw(tsl::gfx::Renderer* renderer) override {
        // Overlay sınırlarını sabitliyoruz
        s32 topBound = 97;
        s32 bottomBound = 647; // 720 - 73
        
        s32 contentHeight = 550;
        s32 y = topBound - m_scrollY;

        // Satırların yarım gözükmesi durumunda çerçevenin dışına taşmaması için donanımsal kırpma (scissoring) açıyoruz
        renderer->enableScissoring(this->getX(), topBound, this->getWidth(), contentHeight);

        for (const auto& pair : m_lines) {
            s32 textTop = y;
            s32 textBottom = y + m_fontSize + 2;

            if (textBottom > topBound && textTop < bottomBound) {
                renderer->drawString(pair.first, false, this->getX() + 15, textBottom, m_fontSize, pair.second);
            }
            y += m_fontSize + 10;
        }

        renderer->disableScissoring();

        // Draw scrollbar
        if (m_maxScrollY > 0) {
            float percent = (float)m_scrollY / (float)m_maxScrollY;
            s32 barHeight = (contentHeight * contentHeight) / (contentHeight + m_maxScrollY);
            if (barHeight < 20) barHeight = 20;
            s32 barY = topBound + percent * (contentHeight - barHeight);
            renderer->drawRect(this->getX() + this->getWidth() - 10, barY, 4, barHeight, tsl::Color(255, 255, 255, 128));
        }
    }

    tsl::elm::Element* requestFocus(tsl::elm::Element* oldFocus, tsl::FocusDirection direction) override {
        return this; // Required to receive input
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState& touchPos, HidAnalogStickState joyStickPosLeft, HidAnalogStickState joyStickPosRight) override {
        bool handled = false;
        
        // Fast scroll with D-pad or Joystick
        if ((keysHeld & HidNpadButton_Up) || joyStickPosLeft.y > 10000 || joyStickPosRight.y > 10000) {
            m_scrollY -= 15; // Faster speed
            handled = true;
        } else if ((keysHeld & HidNpadButton_Down) || joyStickPosLeft.y < -10000 || joyStickPosRight.y < -10000) {
            m_scrollY += 15; // Faster speed
            handled = true;
        }

        // Consume horizontal inputs to prevent libtesla's boundary glow animation
        if ((keysHeld & HidNpadButton_Left) || (keysHeld & HidNpadButton_Right) || 
            joyStickPosLeft.x > 10000 || joyStickPosLeft.x < -10000 ||
            joyStickPosRight.x > 10000 || joyStickPosRight.x < -10000) {
            handled = true;
        }

        if (m_scrollY < 0) m_scrollY = 0;
        if (m_scrollY > m_maxScrollY) m_scrollY = m_maxScrollY;
        
        return handled;
    }
};

class TextLineItem : public tsl::elm::ListItem {
    std::string m_text;
    u16 m_fontSize;
    tsl::Color m_color;
public:
    TextLineItem(const std::string& text, u16 fontSize, tsl::Color color) 
        : tsl::elm::ListItem(""), m_text(text), m_fontSize(fontSize), m_color(color) {
    }
    
    void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
        this->setBoundaries(this->getX(), this->getY(), parentWidth, m_fontSize + 10);
    }

    void draw(tsl::gfx::Renderer* renderer) override {
        // Seçim kutucuğu çizmeyip sadece metni çizeceğiz
        renderer->drawString(m_text, false, this->getX() + 15, this->getY() + m_fontSize + 2, m_fontSize, m_color);
    }
    
    // YENİ EKLENEN KISIM: Ultrahand'in varsayılan seçim kutucuğunu (cursor) tamamen kapatıyoruz!
    void drawHighlight(tsl::gfx::Renderer* renderer) override {}
    void drawFocusBackground(tsl::gfx::Renderer* renderer) override {}
    void drawClickFlash(tsl::gfx::Renderer* renderer) override {}
    void drawClickAnimation(tsl::gfx::Renderer* renderer) override {}
};

// ComboCaptureGui 在上面已完整定义，SettingsGui 进来只需要这一个入口（返回用 goBack 弹栈）
static void openComboCaptureGui(int target) { tsl::changeTo<ComboCaptureGui>(target); }

class HelpGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Yardım & Rehber", "Help & Guide", "帮助 & 指南"), L("[B] Geri", "[B] Back", "[B] 返回"));
        
        auto* scroll = new ScrollText(20);

        std::vector<std::string> linesTR = {
            "Herhangi bir sorun yaşarsanız GitHub'dan veya buralardan bana ulaşabilirsiniz:",
            "",
            "İnstagram: cilsertay",
            "Discord: sertay",
            "",
            "!!!KRİTİK UYARI!!!",
            "Çökmeyi önlemek için UltraHand menüsünden (+ tuşu > System) Overlay Memory değerini 4MB'den 8MB'a yükseltin!",
            "",
            "### 1. API ALMA VE LİMİTLER",
            "Uygulamanın çalışması için bir OCR (Tarama) ve bir Çeviri API'si girmeniz gerekir. Sitelerden ücretsiz hesap açıp anahtar (Key) alabilirsiniz:",
            "",
            "## OCR (Metin Tarama) API'leri",
            "Google Cloud Vision (Önerilen): Aylık 1.000 kullanım ücretsiz. En stabil çalışanıdır.",
            "OCR.space: Günlük 500 kullanım ücretsiz. Kart bilgisi istemeyen iyi bir alternatiftir.",
            "",
            "## Çeviri API'leri",
            "DeepL (Önerilen): Tek seferlik 1.000.000 karakter ücretsiz. En kaliteli çeviriyi sunar. Kotanız bittiğinde yeni ücretsiz hesap açabilirsiniz.",
            "Google Cloud Translate: Aylık 500.000 karakter ücretsiz. Kayıt esnasında kart bilgisi isteyebilir, kotayı aşmadıkça ücret kesmez.",
            "MyMemory: Günlük 5.000 karakter ücretsiz. Uygulamada hazır kurulu gelir, ayardan seçip direkt kullanabilirsiniz.",
            "",
            "### 2. API ANAHTARLARINI YÜKLEME",
            "Aldığınız kodları sisteme kaydetmek için iki yol vardır:",
            "",
            "Switch: Hbmenu > TranslateNX uygulamasını açarak girin.",
            "PC: SD Kart içindeki config/translate/config.ini dosyasını bilgisayarda açıp düzenleyin.",
            "",
            "### 3. KULLANIM ADIMLARI",
            "Oyundayken UltraHand arayüzünü açın. (Ekranın sol kenarından sağa kaydırın veya L + R + Aşağı Yön + Sağ Analoğa basın.)",
            "Menüden TranslateNX'i başlatın (Y tuşu ile kısayol atayabilirsiniz).",
            "Ayarlar'dan kullanacağınız API'leri, Oyun Dilini (Kaynak) ve Kendi Dilinizi (Hedef) seçin.",
            "\"Tam Ekran Çeviri\" ekranın tamamını görme modeliyle çevirir ve çevirileri orijinal metinlerin konumuna yerleştirir ([A] yeniden çevir, [B] çık).",
            "\"Otomatik Çeviri\" oynarken ekranı sürekli tarar ve çeviriyi üst şeritte/özel alanda gösterir.",
        };

        std::vector<std::string> linesEN = {
            "If you have any issues, you can contact me via GitHub or these platforms:",
            "",
            "Instagram: cilsertay",
            "Discord: sertay",
            "",
            "!!!CRITICAL WARNING!!!",
            "To prevent crashes, increase the Overlay Memory from 4MB to 8MB in the UltraHand menu (+ button > System)!",
            "",
            "### 1. GETTING APIs AND LIMITS",
            "To use the app, you need to enter an OCR (Scanning) and a Translation API. You can create a free account and get a Key:",
            "",
            "## OCR (Text Scanning) APIs",
            "Google Cloud Vision (Recommended): 1,000 free uses per month. The most stable option.",
            "OCR.space: 500 free uses per day. A good alternative that doesn't require card info.",
            "",
            "## Translation APIs",
            "DeepL (Recommended): 1,000,000 free characters at once. Offers the highest quality translation. You can create a new free account when you reach the limit.",
            "Google Cloud Translate: 500,000 free characters per month. May require card info during registration, but won't charge as long as you don't exceed the quota.",
            "MyMemory: 5,000 free characters per day. Comes pre-installed, you can just select it from the settings.",
            "",
            "### 2. INSTALLING API KEYS",
            "There are two ways to save the codes you received:",
            "",
            "Switch: Open the TranslateNX app via Hbmenu.",
            "PC: Open and edit the config/translate/config.ini file on your SD Card.",
            "",
            "### 3. USAGE STEPS",
            "Open the UltraHand interface while in-game. (Swipe right from the left edge of the screen or press L + R + D-Pad Down + Right Stick.)",
            "Start TranslateNX from the menu (You can assign a shortcut using the Y button).",
            "Select the APIs, Game Language (Source) and Your Language (Target) from the Settings.",
            "\"Full-screen Translation\" translates the whole screen with a vision model and places each translation at the original text position ([A] retranslate, [B] exit).",
            "\"Auto Translation\" keeps scanning while you play and shows translations in the top bar / custom display region.",
        };

        const auto& lines = (g_config.uiLang == "TR") ? linesTR : linesEN;

        for (const auto& line : lines) {
            if (line.empty()) {
                scroll->addEmptyLine();
            } else {
                scroll->addText(line, tsl::Color(255, 255, 255, 255), 38);
            }
        }

        frame->setContent(scroll);
        return frame;
    }
};

class TranslationDetailGui : public tsl::Gui {
    std::string m_trText;
    std::string m_jpText;
public:
    TranslationDetailGui(const std::string& tr, const std::string& jp) 
        : m_trText(tr), m_jpText(jp) {}

    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("Detaylı Çeviri", "Translation Detail", "详细翻译"), L("[B] Geri", "[B] Back", "[B] 返回"));
        
        auto* scroll = new ScrollText(22);

        scroll->addText(L("Çeviri", "Translation", "翻译"), tsl::Color(0, 255, 0, 255), 40);
        scroll->addText(m_trText, tsl::Color(255, 255, 255, 255), 30); 
        
        scroll->addEmptyLine();
        
        scroll->addText(L("Orijinal Metin", "Original Text", "原文"), tsl::Color(255, 0, 0, 255), 40);
        scroll->addText(m_jpText, tsl::Color(150, 150, 150, 255), 30);

        frame->setContent(scroll);
        return frame;
    }
};

class TranslationItem : public tsl::elm::ListItem {
    std::string m_trText;
    std::string m_jpText;
    std::vector<std::string> m_linesTR;
    std::vector<std::string> m_linesJP;
    u16 m_customHeight;

public:
    TranslationItem(const std::string& tr, const std::string& jp, const std::vector<std::string>& trLines, const std::vector<std::string>& jpLines, u16 height)
        : tsl::elm::ListItem(""), m_trText(tr), m_jpText(jp), m_linesTR(trLines), m_linesJP(jpLines), m_customHeight(height) {
        
        this->setBoundaries(this->getX(), this->getY(), this->getWidth(), height);
        
        this->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<TranslationDetailGui>(this->m_trText, this->m_jpText);
                return true;
            }
            return false;
        });
    }

    void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
        // ListItem::layout resets height to 70. We must override it!
        this->setBoundaries(this->getX() + 3, this->getY(), parentWidth - 6, m_customHeight);
    }

    void draw(tsl::gfx::Renderer* renderer) override {
        s32 x = this->getX();
        s32 y = this->getY();
        s32 w = this->getWidth();
        s32 h = this->getHeight();
        
        if (this->m_focused) {
            renderer->drawRect(x, y, w, h, tsl::Color(255, 255, 255, 50));
        }

        s32 currY = y + 27;
        for (const auto& l : m_linesTR) {
            renderer->drawString(l, false, x + 15, currY, 22, tsl::Color(255, 255, 255, 255));
            currY += 25;
        }
        currY += 2; // Extra padding between TR and JP
        for (const auto& l : m_linesJP) {
            renderer->drawString(l, false, x + 15, currY, 18, tsl::Color(150, 150, 150, 255));
            currY += 20;
        }
        renderer->drawRect(x + 10, y + h - 2, w - 20, 1, tsl::Color(255, 255, 255, 50));
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// SAYFA 2: Ana Çeviri Ekranı (Şeffaf üst bar)
// ═══════════════════════════════════════════════════════════════════════════
class TopBarElement : public tsl::elm::Element {
    std::vector<std::string> m_lines;
public:
    TopBarElement(const std::vector<std::string>& lines) : m_lines(lines) {}

    void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
        this->setBoundaries(parentX, parentY, parentWidth, parentHeight);
    }

    void draw(tsl::gfx::Renderer* renderer) override {
        constexpr u16 barHeight = 80;
        constexpr u16 fontSize  = 26;
        renderer->drawRect(0, 0, 1280, barHeight, tsl::Color(0, 0, 0, 180));

        u16 y = 12;
        for (const auto& line : m_lines) {
            if (y + fontSize > barHeight - 8) break;
            renderer->drawString(line, false, 20, y + fontSize, fontSize, tsl::Color(255, 255, 255, 255));
            y += fontSize + 6;
        }
    }

    bool handleInput(u64, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        return false;
    }
};

class TranslationResultGui : public tsl::Gui {
    size_t m_oldBackgroundAlpha = 0;
public:
    TranslationResultGui() {
        m_oldBackgroundAlpha = tsl::defaultBackgroundAlpha;
        tsl::defaultBackgroundAlpha = 0;
    }

    ~TranslationResultGui() {
        tsl::defaultBackgroundAlpha = m_oldBackgroundAlpha;
    }

    tsl::elm::Element* createUI() override {
        std::lock_guard<std::mutex> lk(g_resultMutex);
        std::vector<std::string> lines;

        if (!g_errorText.empty()) {
            lines = splitTextGlobal(L("HATA: ", "ERROR: ", "错误：") + g_errorText, 55);
        } else if (g_translatedLines.empty()) {
            lines = { L("Çevirilecek yazı bulunamadı.", "No text found to translate.", "未找到可翻译的文字。") };
        } else {
            std::string combined;
            for (const auto& l : g_translatedLines) {
                if (!combined.empty()) combined += " ";
                combined += l;
            }
            lines = splitTextGlobal(combined, 55);
            if (lines.size() > 2) {
                lines.resize(2);
                lines.back() += "...";
            }
        }

        return new TopBarElement(lines);
    }

    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (keysDown & HidNpadButton_B) {
            tsl::goBack();
            return true;
        }
        return false;
    }
};

// 按实际字形宽度换行（Renderer 的 maxWidth 参数是直接裁剪而不是自动换行）。
static std::vector<std::string> wrapToWidth(tsl::gfx::Renderer* renderer, const std::string& text, u32 fontSize, s32 maxWidth) {
    std::vector<std::string> lines;
    std::string line;
    s32 lineW = 0;
    for (size_t i = 0; i < text.size(); ) {
        if (text[i] == '\r' || text[i] == '\n') {
            if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            lines.push_back(line);
            line.clear();
            lineW = 0;
            ++i;
            continue;
        }
        unsigned char fb = (unsigned char)text[i];
        size_t len = 1;
        if ((fb & 0xE0) == 0xC0) len = 2;
        else if ((fb & 0xF0) == 0xE0) len = 3;
        else if ((fb & 0xF8) == 0xF0) len = 4;
        if (i + len > text.size()) len = text.size() - i;
        std::string ch = text.substr(i, len);
        s32 chW = renderer->getTextDimensions(ch, false, fontSize).first;
        if (!line.empty() && lineW + chW > maxWidth) {
            lines.push_back(line);
            line.clear();
            lineW = 0;
            if (ch == " ") { i += len; continue; }
        }
        line += ch;
        lineW += chW;
        i += len;
    }
    if (!line.empty() || lines.empty()) lines.push_back(line);
    return lines;
}

// 顶栏可能占用的最大高度（像素）：4 行 × (字号+行距) + 上下留白。用于自动截屏时裁掉自己画的顶栏。
static int hudMaxBarHeightPx() {
    const int fs = std::max(14, std::min(44, g_config.hudFontSize));
    return 10 * 2 + 4 * (fs + 6) - 6 + 8;
}

// 全屏翻译 GUI（--fullscreen 模式）：整屏截图 → 视觉模型返回「译文 + 原文框坐标」→
// 只在每块原文所在位置铺浅黑底并绘制译文，不整屏压黑、不重复弹“请稍候”。
class FullscreenGui : public tsl::Gui {
public:
    enum class Phase { HideWait, SendPending, Show };

private:
    size_t m_oldBgAlpha = 0;
    Phase  m_phase = Phase::HideWait;
    int    m_waitFrames = 0;
    int    m_retry = 0;       // 模型偶发返回 {"items":[]} 时的自动重试次数（最多 2 次）
    int    m_hideFrames = 30; // 截图前保持全透明的帧数（首次/A 重译为 30；自动刷新只需几帧）
    bool   m_skipSameHash = false; // 自动刷新时：画面与上次相同则不请求模型
    u64    m_lastShotHash = 0;
    u64    m_lastResultTick = 0;   // 上一次结果/错误出现的时刻（用于计算自动刷新间隔）
    std::vector<FullscreenItem> m_items;
    std::string m_error;
    std::vector<uint8_t> m_pendingJpeg;

    void requestRedraw() {
        tsl::clearGlyphCacheNow.store(true, std::memory_order_release);
        tsl::requestFrameSkip.store(false, std::memory_order_release);
    }

    void startRetranslate(const char* why) {
        m_phase = Phase::HideWait;
        m_waitFrames = 0;
        m_hideFrames = 30;
        m_skipSameHash = false;
        m_retry = 0;
        // 保留旧的 m_items：重新翻译期间先继续显示旧译文，新结果回来再整体替换，不闪“请稍候”
        m_error.clear();
        m_pendingJpeg.clear();
        diagLog("fullscreen start (%s)", why);
        requestRedraw();
    }

    // 按原文框大小给译文选字号（只取 4 档固定字号，避免字形缓存按大量字号膨胀）
    static int pickFontSize(int bh) {
        if (bh >= 130) return 34;
        if (bh >= 70)  return 28;
        if (bh >= 36)  return 22;
        return 16;
    }

    // 在原文框内绘制一块译文：按框宽换行，超出行数则截断加省略号，框内垂直居中
    void drawItem(tsl::gfx::Renderer* r, const FullscreenItem& it) {
        if (it.text.empty()) return;
        s32 bx = (s32)(it.x * 1280.0f);
        s32 by = (s32)(it.y * 720.0f);
        s32 bw = (s32)(it.w * 1280.0f);
        s32 bh = (s32)(it.h * 720.0f);
        if (bx < 0) bx = 0;
        if (by < 0) by = 0;
        if (bx > 1279) bx = 1279;
        if (by > 719) by = 719;
        if (bx + bw > 1280) bw = 1280 - bx;
        if (by + bh > 720) bh = 720 - by;
        if (bw < 16 || bh < 10) return;

        // 只在有文字的位置铺浅黑底（原文框 + 6px 边距），不再整屏压黑，画面其余部分保持原样
        const int dim = std::max(0, std::min(12, g_config.fullscreenDim));
        if (dim > 0) {
            const s32 pad = 6;
            s32 x0 = bx - pad; if (x0 < 0) x0 = 0;
            s32 y0 = by - pad; if (y0 < 0) y0 = 0;
            s32 x1 = bx + bw + pad; if (x1 > 1280) x1 = 1280;
            s32 y1 = by + bh + pad; if (y1 > 720) y1 = 720;
            if (x1 > x0 && y1 > y0) r->drawRect(x0, y0, x1 - x0, y1 - y0, tsl::Color(0, 0, 0, (u8)dim));
        }

        const int fs = pickFontSize(bh);
        const int lineH = fs + 2;
        int maxLines = bh / lineH;
        if (maxLines < 1) maxLines = 1;
        if (maxLines > 8) maxLines = 8;

        auto lines = wrapToWidth(r, it.text, (u32)fs, bw);
        bool truncated = false;
        if ((int)lines.size() > maxLines) {
            lines.resize((size_t)maxLines);
            truncated = true;
        }
        if (truncated && !lines.empty()) {
            // 去掉末尾若干字符后加省略号（按 UTF-8 码点回退）
            std::string& last = lines.back();
            while (!last.empty()) {
                unsigned char c = (unsigned char)last.back();
                last.pop_back();
                if ((c & 0xC0) != 0x80) break; // 删完整一个 UTF-8 字符
                while (!last.empty() && ((unsigned char)last.back() & 0xC0) == 0x80) last.pop_back();
                break;
            }
            last += "…";
        }

        int totalH = (int)lines.size() * lineH - 2;
        int ty = by;
        if (totalH < bh) ty = by + (bh - totalH) / 2;

        for (const auto& line : lines) {
            if (!line.empty()) {
                const s32 baseline = ty + fs;
                if (baseline > by + bh + 2 || baseline > 720) break;
                // 与 HUD 的 hud_text_shadow 一致：右下 2px 纯黑投影，再画白字。
                // 之前这里是 1px、alpha=12/15 的淡阴影，在浅黑遮罩上几乎看不出来，等于没加。
                r->drawString(line, false, bx + 2, baseline + 2, (u32)fs, tsl::Color(0, 0, 0, 15));
                r->drawString(line, false, bx, baseline, (u32)fs, tsl::Color(15, 15, 15, 15));
            }
            ty += lineH;
        }
    }

    void drawBottomBar(tsl::gfx::Renderer* r, const std::string& text) {
        auto hd = r->getTextDimensions(text, false, 16);
        const s32 hw = (s32)hd.first + 28;
        const s32 hx = (1280 - hw) / 2;
        r->drawRect(hx, 720 - 30, hw, 26, tsl::Color(0, 0, 0, 10));
        r->drawString(text, false, hx + 14, 720 - 12, 16, tsl::Color(13, 13, 13, 15));
    }

    void drawFullscreen(tsl::gfx::Renderer* r) {
        r->clearScreen();
        if (m_phase == Phase::HideWait) return; // 全透明，等待截图

        if (m_phase == Phase::SendPending) {
            // 重新翻译时旧译文继续显示，只在底部给小号“翻译中…”提示，不再全屏铺黑+盖住画面
            for (const auto& it : m_items) drawItem(r, it);
            drawBottomBar(r, L("Çevriliyor…    [B] Çık", "Translating…    [B] Exit", "翻译中…    [B] 退出"));
            return;
        }

        if (!m_error.empty()) {
            const std::string full = L("HATA: ", "ERROR: ", "错误：") + m_error;
            auto lines = wrapToWidth(r, full, 22, 1160);
            const size_t n = std::min<size_t>(lines.size(), 6);
            s32 maxW = 0;
            for (size_t i = 0; i < n; ++i) {
                auto d = r->getTextDimensions(lines[i], false, 22);
                if ((s32)d.first > maxW) maxW = (s32)d.first;
            }
            const s32 panelW = maxW + 48;
            const s32 panelH = (s32)n * 30 + 20;
            r->drawRect((1280 - panelW) / 2, 26, panelW, panelH, tsl::Color(0, 0, 0, 11));
            s32 y = 48;
            for (size_t i = 0; i < n; ++i) {
                auto d = r->getTextDimensions(lines[i], false, 22);
                r->drawString(lines[i], false, (1280 - (s32)d.first) / 2, y, 22, tsl::Color(15, 6, 6, 15));
                y += 30;
            }
        } else if (m_items.empty()) {
            const std::string msg = L("Çevrilecek metin bulunamadı · [A] Tekrar çevir  [B] Çık", "No text found · [A] Retranslate  [B] Exit", "未找到可翻译的文字 · [A] 重新翻译  [B] 退出");
            auto d = r->getTextDimensions(msg, false, 24);
            const s32 mw = (s32)d.first;
            r->drawRect((1280 - mw) / 2 - 18, 344, mw + 36, 46, tsl::Color(0, 0, 0, 11));
            r->drawString(msg, false, (1280 - mw) / 2, 376, 24, tsl::Color(15, 15, 15, 15));
        } else {
            for (const auto& it : m_items) drawItem(r, it);
        }

        // 底部操作提示条
        const std::string swName = comboName(g_config.fullscreenSwitchCombo & kExitComboMask);
        drawBottomBar(r, L("[A] Tekrar çevir    [B] Tam ekrandan çık    [" + swName + "] Otomatik çeviri",
                           "[A] Retranslate    [B] Exit full-screen    [" + swName + "] Auto (region) translation",
                           "[A] 重新翻译    [B] 退出全屏翻译    [" + swName + "] 切到局部翻译"));
    }

public:
    FullscreenGui() {
        m_oldBgAlpha = tsl::defaultBackgroundAlpha;
        tsl::defaultBackgroundAlpha = 0;
        tsl::requestFrameSkip.store(false, std::memory_order_release);
    }
    ~FullscreenGui() {
        tsl::defaultBackgroundAlpha = m_oldBgAlpha;
        tsl::requestFrameSkip.store(false, std::memory_order_release);
    }

    tsl::elm::Element* createUI() override {
        tsl::hlp::requestForeground(false);
        diagHeap("fullscreen createUI");
        auto* drawer = new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32, s32, s32, s32) {
            this->drawFullscreen(r);
        });
        drawer->setBoundaries(0, 0, 1280, 720);
        return drawer;
    }

    void update() override {
        // 与 HUD 相同：libtesla 显示 overlay 时会抢走焦点，发现被抢回就立即还给游戏，
        // 否则游戏画面会被挂起/遮挡，截不到游戏也看不到下面的画面。
        if (ult::currentForeground.load(std::memory_order_acquire)) {
            ult::currentForeground.store(false, std::memory_order_release);
            tsl::hlp::requestForeground(false);
        }
        if (m_phase == Phase::HideWait) {
            // 先画若干帧全透明画面，让上一帧的遮罩/译文从合成层退掉，capssc 才截到纯游戏画面
            if (m_waitFrames == 0) diagLog("fullscreen update first frame fg=%d", (int)ult::currentForeground.load(std::memory_order_acquire));
            if (++m_waitFrames < m_hideFrames) return;
            // 主循环此刻已持有显示层锁（tnsync::DisplayLock），这里必须跳过 capture 内部的重复加锁
            auto shot = ScreenshotCapture::capture(70, true);
            diagLog("fullscreen capture returned hasImage=%d reason=%s rc=0x%08x size=%zu",
                    (int)shot.hasImage(), shot.failReason ? shot.failReason : "-",
                    (unsigned)shot.failRc, shot.failSize);
            if (!shot.hasImage()) {
                diagLog("fullscreen capture FAILED reason=%s rc=0x%08x size=%zu",
                        shot.failReason ? shot.failReason : "unknown", (unsigned)shot.failRc, shot.failSize);
                m_error = L("无法截取屏幕", "Screenshot could not be captured", "无法截取屏幕");
                m_phase = Phase::Show;
                m_lastResultTick = svcGetSystemTick();
                tsl::requestFrameSkip.store(true, std::memory_order_release);
                return;
            }
            shot.materialize();
            if (shot.oom || shot.jpegData.empty()) {
                diagHeap("fullscreen materialize OOM");
                m_error = L("内存不足：无法处理截图", "Out of memory: screenshot could not be processed", "内存不足：无法处理截图");
                m_phase = Phase::Show;
                m_lastResultTick = svcGetSystemTick();
                tsl::requestFrameSkip.store(true, std::memory_order_release);
                return;
            }
            // 自动刷新：画面 JPEG 与上次发给模型的完全一致时不重复请求，直接恢复旧译文显示
            const u64 shotHash = fnv1a64(shot.jpegData);
            if (m_skipSameHash) {
                m_skipSameHash = false;
                if (shotHash == m_lastShotHash) {
                    diagLog("fullscreen auto refresh: frame unchanged");
                    m_phase = Phase::Show;
                    m_lastResultTick = svcGetSystemTick();
                    requestRedraw();
                    return;
                }
            }
            m_lastShotHash = shotHash;
            m_pendingJpeg = std::move(shot.jpegData);
            diagLog("fullscreen captured bytes=%zu", m_pendingJpeg.size());
            m_phase = Phase::SendPending;
            // 先让主循环画出“翻译中…”这一帧，再在下一帧发请求（HTTP 阻塞数秒）
            tsl::requestFrameSkip.store(false, std::memory_order_release);
            return;
        }

        if (m_phase == Phase::SendPending) {
            // 全局翻译模型选择：OpenAI 视觉模型（openai_vision_*）或“其他接口”（fullscreen_*）
            const bool useOpenAiVision = (g_config.fullscreenApiSource == FullscreenApiSource::OpenAiVision);
            const std::string apiKey  = useOpenAiVision ? g_config.openaiVisionApiKey  : g_config.fullscreenApiKey;
            const std::string baseUrl = useOpenAiVision ? g_config.openaiVisionBaseUrl : g_config.fullscreenBaseUrl;
            const std::string model   = useOpenAiVision ? g_config.openaiModel         : g_config.fullscreenModel;
            // 两套接口都按 fullscreen_disable_thinking 决定是否附带 WorkBuddy 的 thinking:disabled；
            // 若“OpenAI 视觉模型”配的是严格官方接口（可能拒绝未知字段），把该开关关掉即可。
            const bool disableThinking = g_config.fullscreenDisableThinking;
            diagLog("fullscreen request source=%s model=%s base=%.80s thinking_off=%d ocr_mode=%d",
                    useOpenAiVision ? "openai_vision" : "custom", model.c_str(), baseUrl.c_str(),
                    (int)disableThinking, (int)g_config.fullscreenOcrMode);
            FullscreenResult res;
            bool ocrDone = false;
            if (g_config.fullscreenOcrMode) {
                // OCR blocks + built-in pre-translate lookup + batched text translation
                auto ocr = Fullscreen::runOpenAiVisionOcr(m_pendingJpeg, apiKey, baseUrl, model,
                                                          g_config.srcLang, disableThinking);
                if (ocr.success && !ocr.blocks.empty()) {
                    const size_t nb = ocr.blocks.size();
                    std::vector<std::string> sources;
                    sources.reserve(nb);
                    for (const auto& b : ocr.blocks) sources.push_back(b.source);
                    std::vector<PreTranslateHit> hits(nb);
                    if (g_config.pretranslateEnabled) {
                        hits = PreTranslate::lookup(sources, g_config.pretranslatePath, g_config.pretranslateThreshold);
                    }
                    std::vector<std::string> texts(nb);
                    size_t preHitCount = 0;
                    std::vector<size_t> missIdx;
                    std::vector<std::string> missLines;
                    for (size_t i = 0; i < nb; ++i) {
                        if (!hits[i].translation.empty()) { texts[i] = hits[i].translation; ++preHitCount; }
                        else { missIdx.push_back(i); missLines.push_back(sources[i]); }
                    }
                    bool transOk = missLines.empty();
                    if (!missLines.empty()) {
                        auto trr = Fullscreen::translateTexts(missLines, apiKey, baseUrl, model,
                                                              g_config.srcLang, g_config.dstLang, disableThinking);
                        if (trr.success && trr.translations.size() == missIdx.size()) {
                            for (size_t k = 0; k < missIdx.size(); ++k) texts[missIdx[k]] = trr.translations[k];
                            transOk = true;
                        } else {
                            diagLog("fullscreen ocr translate fail: %.100s", trr.errorMsg.c_str());
                        }
                    }
                    res.success = true;
                    res.rawReply = ocr.rawReply;
                    for (size_t i = 0; i < nb; ++i) {
                        if (texts[i].empty()) continue;
                        FullscreenItem it;
                        it.text = texts[i];
                        it.x = ocr.blocks[i].x; it.y = ocr.blocks[i].y;
                        it.w = ocr.blocks[i].w; it.h = ocr.blocks[i].h;
                        res.items.push_back(std::move(it));
                    }
                    diagLog("fullscreen ocr blocks=%zu prehits=%zu trans_ok=%d items=%zu",
                            nb, preHitCount, (int)transOk, res.items.size());
                    ocrDone = !res.items.empty();
                } else {
                    diagLog("fullscreen ocr failed/empty ok=%d err=%.100s -> fallback direct",
                            (int)ocr.success, ocr.errorMsg.c_str());
                }
            }
            if (!ocrDone) {
                res = Fullscreen::runOpenAiVisionTranslate(std::move(m_pendingJpeg),
                                                                apiKey,
                                                                baseUrl,
                                                                model,
                                                                g_config.srcLang,
                                                                g_config.dstLang,
                                                                disableThinking);
            }
            m_pendingJpeg.clear();
            const size_t got = res.items.size();
            diagLog("fullscreen result ok=%d items=%zu err=%.100s",
                    (int)res.success, got, res.errorMsg.c_str());
            if (!res.rawReply.empty()) diagLog("fullscreen raw=%.240s", res.rawReply.c_str());
            // 模型偶发误判“画面无文字”返回 {"items":[]}（实机日志出现过一次，按 A 重试就有结果）。
            // 自动重新截屏重试，最多 2 次，避免直接把“未找到可翻译的文字”甩给用户。
            if (res.success && got == 0 && m_retry < 2) {
                ++m_retry;
                diagLog("fullscreen empty result, auto retry %d", m_retry);
                m_phase = Phase::HideWait;
                m_waitFrames = 0;
                m_hideFrames = 4;
                m_skipSameHash = false;
                requestRedraw();
                return;
            }
            if (res.success) {
                if (got > 0) {
                    m_items = std::move(res.items);
                    m_error.clear();
                    m_retry = 0;
                } else {
                    m_items.clear();
                    m_error.clear();
                }
            } else {
                m_items.clear();
                m_error = res.errorMsg;
            }
            m_phase = Phase::Show;
            m_lastResultTick = svcGetSystemTick();
            requestRedraw(); // 清字形缓存 + 立即重绘一帧
            tsl::requestFrameSkip.store(true, std::memory_order_release);
            return;
        }

        // Show：静态画面，10fps 重绘节流（与 HUD 相同，保持显示层有帧便于截屏）；
        // 开启全屏自动刷新时，每隔约 1.5s（错误时 3s）短暂透明几帧截一张游戏画面，
        // 画面变化才重新请求模型，旧译文会在请求期间继续保留显示。
        tsl::requestFrameSkip.store(true, std::memory_order_release);
        if (g_config.fullscreenAutoRefresh && m_lastResultTick != 0) {
            const u64 elapsedMs = armTicksToNs(svcGetSystemTick() - m_lastResultTick) / 1000000ULL;
            const u64 intervalMs = m_error.empty() ? 1500ULL : 3000ULL;
            if (elapsedMs >= intervalMs) {
                m_phase = Phase::HideWait;
                m_waitFrames = 0;
                m_hideFrames = 4;
                m_retry = 0;
                m_skipSameHash = m_error.empty();
                m_error.clear();
                m_pendingJpeg.clear();
                requestRedraw();
            }
        }
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (keysDown & HidNpadButton_B) {
            diagLog("fullscreen exit by B");
            tsl::Overlay::get()->close();
            return true;
        }
        if (keysDown & HidNpadButton_A) {
            if (m_phase == Phase::Show) startRetranslate("A");
            return true;
        }
        // 按配置的组合键（默认 [-]）直接切换到局部翻译（复用已有识别区域/显示区域的自动翻译 HUD）
        const u64 fsSwitch = g_config.fullscreenSwitchCombo & kExitComboMask;
        if (fsSwitch != 0 && (keysHeld & fsSwitch) == fsSwitch && (keysDown & fsSwitch) != 0) {
            diagLog("fullscreen switch to local/hud combo=0x%llx (%s)", (unsigned long long)fsSwitch, comboName(fsSwitch).c_str());
            g_autoMode = true;
            resetTranslationState();
            g_translating = false;
            relaunchSelf("--hud");
            return true;
        }
        return true; // 全屏层持有输入焦点，吞掉其它按键避免游戏误操作
    }
};

// ─── 网页配置（--webconfig）：Switch 屏幕显示二维码，手机浏览器读取/修改/写回配置 ───
class WebConfigGui : public tsl::Gui {
    size_t m_oldBgAlpha = 0;
    std::string m_url;
    std::string m_err;
    bool m_started = false;
    bool m_savedMsg = false;

    void requestRedraw() {
        tsl::requestFrameSkip.store(false, std::memory_order_release);
    }

    void draw(tsl::gfx::Renderer* r) {
        r->clearScreen();
        r->drawRect(0, 0, 1280, 720, tsl::Color(0, 0, 0, 14));

        // 标题
        r->drawString(L("Telefonla Tarayıp API Ayarları", "Scan with phone to configure APIs", "扫码在手机上配置 API"),
                      false, 70, 68, 30, tsl::Color(15, 15, 15, 15));

        // 左侧二维码白底框
        const s32 qx = 70, qy = 110, qbox = 440;
        r->drawRect(qx, qy, qbox, qbox, tsl::Color(15, 15, 15, 15));
        const int n = WebConfig::qrSize();
        if (n > 0) {
            int scale = qbox / (n + 8);
            if (scale < 1) scale = 1;
            const s32 total = n * scale;
            const s32 ox = qx + (qbox - total) / 2;
            const s32 oy = qy + (qbox - total) / 2;
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x)
                    if (WebConfig::qrModule(x, y))
                        r->drawRect(ox + x * scale, oy + y * scale, scale, scale, tsl::Color(0, 0, 0, 15));
        }

        const s32 tx = 560;
        s32 y = 130;
        if (!m_started) {
            const std::string full = L("HATA: ", "ERROR: ", "错误：") + m_err;
            auto lines = wrapToWidth(r, full, 24, 650);
            for (size_t i = 0; i < lines.size() && i < 6; ++i) {
                r->drawString(lines[i], false, tx, y, 24, tsl::Color(15, 6, 6, 15));
                y += 34;
            }
        } else {
            r->drawString(L("1. 手机连接与 Switch 相同的 Wi-Fi", "1. Connect your phone to the same Wi-Fi as the Switch", "1. 手机连接与 Switch 相同的 Wi-Fi"),
                          false, tx, y, 22, tsl::Color(15, 15, 15, 15));
            y += 54;
            r->drawString(L("2. 扫描左侧二维码，或在浏览器打开：", "2. Scan the QR code, or open in your browser:", "2. 扫描左侧二维码，或在浏览器打开："),
                          false, tx, y, 20, tsl::Color(13, 13, 13, 15));
            y += 46;
            r->drawString(m_url, false, tx, y, 24, tsl::Color(3, 15, 6, 15));
            y += 66;
            r->drawString(L("3. 在网页里修改 API Key、接口地址、模型选择，", "3. Edit API keys, base URLs and model choices in the page,", "3. 在网页里修改 API Key、接口地址、模型选择，"),
                          false, tx, y, 21, tsl::Color(15, 15, 15, 15));
            y += 34;
            r->drawString(L("点「保存到 Switch」会直接写入 config.ini。", "then tap \"Save to Switch\" to write config.ini.", "点「保存到 Switch」会直接写入 config.ini。"),
                          false, tx, y, 21, tsl::Color(15, 15, 15, 15));
            y += 70;
            if (m_savedMsg) {
                r->drawString(L("已保存到 Switch！按 B 退出，重新打开翻译即可生效", "Saved to Switch! Press B to exit, then reopen translation.", "已保存到 Switch！按 B 退出，重新打开翻译即可生效"),
                              false, tx, y, 22, tsl::Color(3, 15, 5, 15));
            } else {
                r->drawString(L("等待手机连接…", "Waiting for phone…", "等待手机连接…"),
                              false, tx, y, 22, tsl::Color(15, 13, 3, 15));
            }
        }

        const std::string hint = L("[B] Çık", "[B] Exit", "[B] 退出");
        auto hd = r->getTextDimensions(hint, false, 16);
        const s32 hw = (s32)hd.first + 28;
        const s32 hx = 1230 - hw;
        r->drawRect(hx, 720 - 34, hw, 26, tsl::Color(0, 0, 0, 11));
        r->drawString(hint, false, hx + 14, 720 - 16, 16, tsl::Color(13, 13, 13, 15));
    }

public:
    WebConfigGui() {
        m_oldBgAlpha = tsl::defaultBackgroundAlpha;
        tsl::defaultBackgroundAlpha = 0;
        tsl::requestFrameSkip.store(false, std::memory_order_release);
    }
    ~WebConfigGui() {
        WebConfig::stop();
        tsl::defaultBackgroundAlpha = m_oldBgAlpha;
        tsl::requestFrameSkip.store(false, std::memory_order_release);
    }

    tsl::elm::Element* createUI() override {
        diagHeap("webconfig createUI");
        m_started = WebConfig::start(m_url);
        if (!m_started) m_err = WebConfig::lastError();
        diagLog("webconfig start ok=%d err=%.80s", (int)m_started, m_err.c_str());
        auto* drawer = new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32, s32, s32, s32) {
            this->draw(r);
        });
        drawer->setBoundaries(0, 0, 1280, 720);
        return drawer;
    }

    void update() override {
        WebConfig::poll();
        if (WebConfig::takeSaved()) {
            g_config = ConfigManager::load();
            m_savedMsg = true;
            diagLog("webconfig saved from phone");
            requestRedraw();
        }
        tsl::requestFrameSkip.store(true, std::memory_order_release);
    }

    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        if (keysDown & HidNpadButton_B) {
            diagLog("webconfig exit by B");
            tsl::Overlay::get()->close();
            return true;
        }
        return true;
    }
};

class WebConfigOverlay : public tsl::Overlay {
public:
    void initServices() override {
        diagHeap("webconfig initServices(before)");
        diagHeap("webconfig initServices(after)");
    }
    void exitServices() override {
        WebConfig::stop();
        diagLog("webconfig exitServices done");
    }
    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        g_config = ConfigManager::load();
        ult::useHapticFeedback = false;
        tsl::overrideBackButton = true;
        tsl::disableHiding = true;
        ult::useSwipeToOpen = false;
        ult::useLaunchCombos = false;
        return initially<WebConfigGui>();
    }
};

// 常驻 HUD（--hud 模式）的顶部译文条：覆盖全屏 1280x720 透明画布，游戏仍在底下运行并接收输入。
class AutoTranslationElement : public tsl::elm::Element {
public:
    // 设置自动顶栏覆盖整个屏幕画布。
    void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
        this->setBoundaries(parentX, parentY, parentWidth, parentHeight);
    }

    // 每帧绘制：先清成全透明（双缓冲下不擦除会残留上一句/闪烁），再按设置画顶栏。
    // 多源翻译（g_translatedLines 多条）每个来源单独一行，不做空格拼接。
    void draw(tsl::gfx::Renderer* renderer) override {
        // 清屏为全透明：libtesla 双缓冲交替显示，若不每帧擦除，旧文字会残留在另一个缓冲里，
        // 表现为“上一句译文没消掉”和顶栏一直闪。
        renderer->clearScreen();

        const u32 fontSize = (u32)std::max(14, std::min(44, g_config.hudFontSize));
        const u16 lineGap = 6;
        const u16 lineH   = (u16)(fontSize + lineGap);
        const bool barBg  = g_config.hudBarBg;
        const bool custom = g_config.displayRegion.enabled;

        // 自定义“翻译显示区域”的像素矩形；未开启时沿用旧的顶部通栏（1280 宽）
        s32 rx = 0, ry = 0, rw = 1280, rh = 0;
        if (custom) {
            rx = (s32)(g_config.displayRegion.x * 1280.0f);
            ry = (s32)(g_config.displayRegion.y * 720.0f);
            rw = (s32)(g_config.displayRegion.w * 1280.0f);
            rh = (s32)(g_config.displayRegion.h * 720.0f);
            if (rx < 0) rx = 0;
            if (ry < 0) ry = 0;
            if (rx > 1279) rx = 1279;
            if (ry > 719) ry = 719;
            if (rw < 48) rw = 48;
            if (rh < 36) rh = 36;
            if (rx + rw > 1280) rw = 1280 - rx;
            if (ry + rh > 720) rh = 720 - ry;
        }
        const u16 padX = custom ? 16 : 20;
        const u16 padY = custom ? 8 : 10;

        size_t maxLines = 4;
        if (custom) {
            s32 fit = (rh - padY * 2 + lineGap) / (s32)lineH;
            if (fit < 1) fit = 1;
            maxLines = (size_t)std::min<s32>(fit, 8);
        }

        bool error = false;
        std::vector<std::string> sourceLines;
        {
            std::lock_guard<std::mutex> lk(g_resultMutex);
            if (!g_errorText.empty()) {
                error = true;
                sourceLines.push_back(L("HATA: ", "ERROR: ", "错误：") + g_errorText);
            } else {
                for (const auto& l : g_translatedLines) {
                    if (!l.empty()) sourceLines.push_back(l);
                }
            }
        }

        std::vector<std::string> lines;
        bool truncated = false;
        const s32 maxW = (custom ? rw : 1280) - padX * 2;
        for (const auto& src : sourceLines) {
            auto wrapped = wrapToWidth(renderer, src, fontSize, maxW);
            for (auto& wl : wrapped) {
                if (lines.size() >= maxLines) { truncated = true; break; }
                lines.push_back(std::move(wl));
            }
            if (truncated) break;
        }
        if (lines.empty()) {
            // “自动翻译已开启 · 按 [-] 退出”只在本次打开 HUD 的前 3 秒显示一次；
            // 之后没有文字/没有错误就完全透明隐藏，不再常驻占屏。
            constexpr u64 INTRO_HINT_MS = 3000;
            const u64 elapsedMs = (g_hudStartTick != 0)
                ? armTicksToNs(svcGetSystemTick() - g_hudStartTick) / 1000000ULL
                : 0;
            if (elapsedMs >= INTRO_HINT_MS) {
                return; // 已 clearScreen，保持全透明（按 [-] + L + R 仍可退出）
            }
            lines.push_back(L("Otomatik çeviri açık · [-] + L + R ile çık", "Auto translation on · press [-] + L + R to stop", "自动翻译已开启 · 按 [-] + L + R 退出"));
        }
        if (truncated && !lines.empty()) {
            lines.back() += "...";
        }

        s32 textX, textY;
        if (custom) {
            if (barBg) {
                // Color 通道是 4bit：11/15 ≈ 73% 不透明的黑底，铺满整个自定义显示区域
                renderer->drawRect(rx, ry, rw, rh, tsl::Color(0, 0, 0, 11));
            }
            textX = rx + padX;
            textY = ry + padY;
        } else {
            const u16 barH = (u16)(padY * 2 + lines.size() * lineH - lineGap);
            if (barBg) {
                renderer->drawRect(0, 0, 1280, barH, tsl::Color(0, 0, 0, 11));
            }
            textX = padX;
            textY = padY;
        }
        // 诊断：HUD 实际要绘制的行内容/位置变化时记一次（排查“收到译文但没显示”）
        {
            static std::string s_lastDrawn;
            std::string cur;
            for (const auto& l : lines) { cur += l; cur.push_back('\x1e'); }
            cur += error ? "|E" : "|N";
            if (cur != s_lastDrawn) {
                s_lastDrawn = cur;
                diagLog("hud draw lines=%zu error=%d x=%d y=%d w=%d h=%d text=%.120s",
                        lines.size(), (int)error, (int)textX, (int)textY, custom ? (int)rw : 1280,
                        custom ? (int)rh : (int)(lines.size() * lineH), lines.empty() ? "" : lines[0].c_str());
            }
        }
        for (const auto& line : lines) {
            // 文字阴影改为可选（hud_text_shadow，默认关）：关黑框时此前固定的 x+2/y+2 投影会显得文字有一层阴影
            if (!barBg && g_config.hudTextShadow) {
                renderer->drawString(line, false, textX + 2, textY + (s32)fontSize - 3, fontSize, tsl::Color(0, 0, 0, 15));
            }
            renderer->drawString(line, false, textX, textY + (s32)fontSize - 5, fontSize,
                                 error ? tsl::Color(255, 120, 120, 255) : tsl::Color(255, 255, 255, 255));
            textY += lineH;
        }
    }

    // 顶部浮层不抢占游戏按键焦点。
    bool handleInput(u64, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        return false;
    }
};

// 自动模式 GUI：定时截取游戏层，并在文字变化后发送一次翻译请求。
class AutoTranslationGui : public tsl::Gui {
    size_t m_oldBackgroundAlpha = 0;
    int m_frames = 0;

public:
    // 让自动翻译保持透明顶栏样式。
    AutoTranslationGui() {
        m_oldBackgroundAlpha = tsl::defaultBackgroundAlpha;
        tsl::defaultBackgroundAlpha = 0;
    }

    // 退出自动模式时恢复 Overlay 的背景设置。
    ~AutoTranslationGui() {
        tsl::defaultBackgroundAlpha = m_oldBackgroundAlpha;
    }

    // 创建动态译文顶栏并把输入焦点还给游戏。
    tsl::elm::Element* createUI() override {
        tsl::hlp::requestForeground(false);
        g_hudStartTick = svcGetSystemTick();
        diagLog("HUD createUI fb=%ux%u default=%u fg=%d",
                (unsigned)tsl::cfg::FramebufferWidth, (unsigned)tsl::cfg::FramebufferHeight,
                (unsigned)ult::DefaultFramebufferWidth,
                (int)ult::currentForeground.load(std::memory_order_acquire));
        diagHeap("HUD createUI");
        auto* drawer = new AutoTranslationElement();
        drawer->setBoundaries(0, 0, 1280, 720);
        return drawer;
    }

    // 帧循环：释放输入焦点给游戏 + 定时调度后台线程（截屏/裁剪/OCR/翻译都在后台线程里做）。
    void update() override {
        static int s_frame = 0;
        ++s_frame;
        if (s_frame == 1) {
            diagLog("update first frame fg=%d", (int)ult::currentForeground.load(std::memory_order_acquire));
        }
        // 每 5 秒记录一次堆/内存快照（10fps 节流下不能用帧数计数）
        {
            static u64 s_lastTickLog = 0;
            const u64 nowTick = svcGetSystemTick();
            if (s_lastTickLog == 0 || armTicksToNs(nowTick - s_lastTickLog) >= 5'000'000'000ULL) {
                s_lastTickLog = nowTick;
                diagHeap("hud tick");
                diagLog("hud tick frames=%d", s_frame);
            }
        }

        // libtesla 显示 overlay 时会 requestForeground(true) 抢走游戏输入；
        // 一旦发现焦点被抢回就立刻还给游戏（不再每 15 帧盲目重设，避免频繁焦点切换）。
        if (ult::currentForeground.load(std::memory_order_acquire)) {
            diagLog("fg stolen by overlay -> release to game (frame=%d)", s_frame);
            tsl::hlp::requestForeground(false);
        }

        // 按需渲染：只有译文/错误/开场提示内容变化时才重绘一帧。
        // 若一直 60fps 调 Renderer::startFrame/endFrame，会每帧在 framebufferBegin/End → nvFenceWait
        // 等显示层 GPU fence，23.6.0 上运行 1~4 分钟后主线程会随机 2168-0001（Instruction Abort）。
        {
            std::string sig;
            {
                std::lock_guard<std::mutex> lk(g_resultMutex);
                sig = g_errorText;
                sig.push_back('\x1f');
                for (const auto& l : g_translatedLines) { sig += l; sig.push_back('\x1e'); }
            }
            const u64 elapsedMs = (g_hudStartTick != 0)
                ? armTicksToNs(svcGetSystemTick() - g_hudStartTick) / 1000000ULL : 0;
            if (elapsedMs < 3400) sig += "|intro";
            static std::string s_lastSig;
            if (sig != s_lastSig) {
                s_lastSig = sig;
                tsl::requestFrameSkip.store(false, std::memory_order_release);
                // 译文变化后清一次字形缓存，避免多轮翻译的汉字位图不断累积、堆碎片增长
                tsl::clearGlyphCacheNow.store(true, std::memory_order_release);
            } else {
                tsl::requestFrameSkip.store(g_autoMode, std::memory_order_release);
            }
        }

        if (!g_autoMode) return;

        static int s_spawnFails = 0;
        static int s_spawnCooldown = 0;
        if (s_spawnCooldown > 0) { --s_spawnCooldown; return; }
        if (g_translating.load() || g_workerBusy.load(std::memory_order_acquire)) return;
        // 自适应间隔：刚翻完立即查下一句(约65ms)；画面/文字没变时降频(约0.5s)；出错快速重试(约0.13s)
        const int outcome = g_workerOutcome.load(std::memory_order_acquire);
        const int interval = (outcome == 1) ? AUTO_CAPTURE_INTERVAL_IDLE
                           : (outcome == 2) ? AUTO_CAPTURE_INTERVAL_ERROR
                                            : AUTO_CAPTURE_INTERVAL_ACTIVE;
        if (++m_frames < interval) return;
        m_frames = 0;
        if (!g_workerThreadAlive && !startTranslateWorker()) {
            ++s_spawnFails;
            s_spawnCooldown = 60;
            return;
        }
        g_translating = true;
        g_workerBusy.store(true, std::memory_order_release);
        eventFire(&g_workerEvent);
    }

    // 退出自动翻译：同时按住用户设置的组合键（默认 [-] + L + R）。
    // 组合键可在 设置 → 退出自动翻译组合键 里自行录制，避免和游戏按键冲突。
    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        const u64 exitCombo = g_config.hudExitCombo & kExitComboMask;
        if (exitCombo != 0 && (keysHeld & exitCombo) == exitCombo && (keysDown & exitCombo) != 0) {
            diagLog("HUD exit combo pressed combo=0x%llx (%s)", (unsigned long long)exitCombo, comboName(exitCombo).c_str());
            g_autoMode = false;
            g_translating = false;
            tsl::requestFrameSkip.store(false, std::memory_order_release);
            tsl::Overlay::get()->close();
            return true;
        }
        // 切到全局（全屏翻译）组合键（默认 [-]）
        const u64 switchCombo = g_config.hudSwitchCombo & kExitComboMask;
        if (switchCombo != 0 && (keysHeld & switchCombo) == switchCombo && (keysDown & switchCombo) != 0) {
            diagLog("HUD switch to fullscreen combo=0x%llx (%s)", (unsigned long long)switchCombo, comboName(switchCombo).c_str());
            g_autoMode = false;
            g_translating = false;
            tsl::requestFrameSkip.store(false, std::memory_order_release);
            relaunchSelf("--fullscreen");
            return true;
        }
        // libtesla 的通用返回逻辑会把 B 当成“后退”关闭 overlay，这里拦下来把按键让回游戏
        if (keysDown & HidNpadButton_B) return true;
        return false;
    }
};

// ─── Global olarak çekilen fotoğrafı saklayalım ───────────────────────────
static std::vector<uint8_t> g_screenshotData;

class LoadingGui : public tsl::Gui {
    int m_frames = 0;
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(L("TranslateNX", "TranslateNX", "TranslateNX"), L("Lütfen Bekleyin...", "Please Wait...", "请稍候..."));
        auto* list = new tsl::elm::List();
        list->addItem(new tsl::elm::ListItem(L("Çeviri yapılıyor...", "Translating...", "正在翻译...")));
        frame->setContent(list);
        return frame;
    }
    
    void update() override {
        m_frames++;
        // Ekrana loading arayüzünün çizilmesi için 2 kare bekle
        if (m_frames == 2) {
            // Ana thread üzerinde senkron olarak çalıştır (sysmodule'de std::thread crash'e sebep oluyor)
            doTranslate(std::move(g_screenshotData));
            g_screenshotData.clear();

            // Tek adımda sonuç ekranına geç; aynı frame içinde önce geri dönmek çökebiliyor.
            tsl::swapTo<TranslationResultGui>();
        }
    }
    
    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        return false; // İşlem bitene kadar B'ye basıp çıkmasını engelle
    }
};

class ScreenshotWaitGui : public tsl::Gui {
    int m_frames = 0;
public:
    tsl::elm::Element* createUI() override {
        // Tamamen seffaf element, menuyu gizler
        auto* dummy = new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32, s32, s32, s32){
            r->clearScreen();
        });
        dummy->setBoundaries(0, 0, 1280, 720);
        return dummy;
    }
    
    void update() override {
        m_frames++;
        // Menünün tamamen ekrandan kaymasını beklemek için 40 kare (~0.6 sn) bekle
        if (m_frames == 40) {
            // Ekran tam temizken çekim yap
            // 主循环此刻已持有显示层锁，capture 内部不能再锁一次
            auto shot = ScreenshotCapture::capture(65, true);
            // 局部识别开启时，只裁剪指定区域再发给 OCR（提速 + 聚焦对话框）；未开启时用整图
            if (g_config.ocrRegion.enabled) {
                shot.regionCrop(g_config.ocrRegion.x, g_config.ocrRegion.y,
                                g_config.ocrRegion.w, g_config.ocrRegion.h);
            } else {
                shot.materialize();
            }
            g_lastShot = std::move(shot);
            g_screenshotData = std::move(g_lastShot.jpegData);

            // Aynı frame içinde geri dönüp tekrar geçmek yerine tek hamlede ilerle.
            tsl::swapTo<LoadingGui>();
        }
    }
    
    bool handleInput(u64 keysDown, u64, const HidTouchState&, HidAnalogStickState, HidAnalogStickState) override {
        return false;
    }
};

// 清空上一轮结果，准备开始新的翻译流程。
static void resetTranslationState() {
    std::lock_guard<std::mutex> lk(g_resultMutex);
    g_ocrWords.clear();
    g_translatedLines.clear();
    g_errorText.clear();
    g_originalText.clear();
    g_lastAutoSourceText.clear();
    g_lastNonEmptyTranslationTick = 0;
}

// 启动手动单次翻译，保留原有的截图后显示结果流程。
static void beginManualTranslation() {
    g_autoMode = false;
    resetTranslationState();
    g_translating = true;
    tsl::changeTo<ScreenshotWaitGui>();
}

// 启动常驻自动翻译顶栏：重新拉起本 overlay 进入 --hud 模式（1280x720 全屏透明层 + requestForeground(false)）。
static void beginAutoTranslation() {
    g_autoMode = true;
    resetTranslationState();
    g_translating = false;
    relaunchSelf("--hud");
}

// 启动全屏翻译：重新拉起本 overlay 进入 --fullscreen 模式（整屏视觉模型翻译 + 原位覆盖显示）。
static void beginFullscreenTranslation() {
    g_autoMode = false;
    resetTranslationState();
    g_translating = false;
    relaunchSelf("--fullscreen");
}

class TranslateGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame(
            "TranslateNX",
            "by SertAy - 1.6.0");

        auto* list = new tsl::elm::List();

        auto* fullscreenBtn = new tsl::elm::ListItem(
            L("Tam Ekran Çeviri (görme modeli)", "Full-screen Translation (vision)", "全屏翻译（视觉模型）"));
        fullscreenBtn->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                beginFullscreenTranslation();
                return true;
            }
            return false;
        });
        list->addItem(fullscreenBtn);

        auto* autoTranslateBtn = new tsl::elm::ListItem(
            L("Otomatik Çeviri (oynarken)", "Auto Translation (while playing)", "自动翻译（边玩边翻译）"));
        autoTranslateBtn->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                beginAutoTranslation();
                return true;
            }
            return false;
        });
        list->addItem(autoTranslateBtn);

        auto* helpItem = new tsl::elm::ListItem(L("Yardım & Rehber", "Help & Guide", "帮助 & 指南"));
        helpItem->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<HelpGui>();
                return true;
            }
            return false;
        });
        list->addItem(helpItem);
        
        auto* settingsBtn = new tsl::elm::ListItem(L("Ayarlar", "Settings", "设置"));
        settingsBtn->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<SettingsGui>();
                return true;
            }
            return false;
        });
        list->addItem(settingsBtn);

        frame->setContent(list);
        return frame;
    }

    void update() override {
        // Removed g_forceClose logic to prevent use-after-free crashes.
    }

    bool handleInput(u64 keysDown, u64,
                     const HidTouchState&,
                     HidAnalogStickState, HidAnalogStickState) override {
        if (keysDown & HidNpadButton_Y) {
            tsl::changeTo<SettingsGui>();
            return true;
        }
        return false;
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// OCR 识别区域编辑器（--region 模式）：1280x720 全屏透明浮层
// 参考 MoeTranslate 的 CropView：手指直接拖动选区 —— 框内移动 / 四角缩放 / 空白处重新拉框
// ═══════════════════════════════════════════════════════════════════════════
class RegionEditorGui : public tsl::Gui {
    enum DragMode { DRAG_NONE = 0, DRAG_LT, DRAG_RT, DRAG_LB, DRAG_RB, DRAG_MOVE, DRAG_NEW };

    float     m_x = 0.0f, m_y = 0.0f, m_w = 1.0f, m_h = 1.0f; // 编辑中的归一化选区
    bool      m_enabled = false; // 开关（OCR: 局部识别；显示区域: 自定义显示区域）
    bool      m_isDisplay = false; // 编辑目标：true=翻译显示区域 false=OCR识别区域
    size_t    m_oldBgAlpha = 0;

    int   m_drag = DRAG_NONE;
    bool  m_touching = false;
    float m_moveOffX = 0.0f, m_moveOffY = 0.0f;
    float m_newStartX = 0.0f, m_newStartY = 0.0f;

    static constexpr float MIN_SIZE = 48.0f; // 选区最小像素尺寸

    void getPx(float& x, float& y, float& w, float& h) const {
        x = m_x * 1280.0f;
        y = m_y * 720.0f;
        w = m_w * 1280.0f;
        h = m_h * 720.0f;
    }

    // 以像素坐标写回归一化选区，并夹在 1280x720 屏幕内。
    void setPx(float x, float y, float w, float h) {
        if (w < MIN_SIZE) w = MIN_SIZE;
        if (h < MIN_SIZE) h = MIN_SIZE;
        if (w > 1280.0f) w = 1280.0f;
        if (h > 720.0f) h = 720.0f;
        if (x < 0.0f) x = 0.0f;
        if (y < 0.0f) y = 0.0f;
        if (x + w > 1280.0f) x = 1280.0f - w;
        if (y + h > 720.0f)  y = 720.0f - h;
        m_x = x / 1280.0f;
        m_y = y / 720.0f;
        m_w = w / 1280.0f;
        m_h = h / 720.0f;
    }

    // 把当前编辑结果写回对应配置并存盘
    void commitToConfig() {
        if (m_isDisplay) {
            g_config.displayRegion.x = m_x;
            g_config.displayRegion.y = m_y;
            g_config.displayRegion.w = m_w;
            g_config.displayRegion.h = m_h;
            g_config.displayRegion.enabled = m_enabled;
        } else {
            g_config.ocrRegion.x = m_x;
            g_config.ocrRegion.y = m_y;
            g_config.ocrRegion.w = m_w;
            g_config.ocrRegion.h = m_h;
            g_config.ocrRegion.enabled = m_enabled;
        }
        ConfigManager::save(g_config);
    }

    void drawOverlay(tsl::gfx::Renderer* r) {
        r->clearScreen();
        const s32 x = (s32)(m_x * 1280.0f);
        const s32 y = (s32)(m_y * 720.0f);
        const s32 w = (s32)(m_w * 1280.0f);
        const s32 h = (s32)(m_h * 720.0f);

        // 选区外压暗（MoeTranslate CropView 风格）
        const tsl::Color shade(0, 0, 0, 140);
        r->drawRect(0, 0, 1280, y, shade);
        r->drawRect(0, y + h, 1280, 720 - (y + h), shade);
        r->drawRect(0, y, x, h, shade);
        r->drawRect(x + w, y, 1280 - (x + w), h, shade);

        // 选框边框 + 四角手柄
        r->drawRect(x, y, w, h, tsl::Color(255, 60, 60, 255));
        r->drawRect(x + 2, y + 2, w - 4, h - 4, tsl::Color(255, 60, 60, 120));
        const s32 hl = 26;
        const tsl::Color hc(255, 255, 255, 255);
        r->drawRect(x - 3, y - 3, hl, 6, hc);              r->drawRect(x - 3, y - 3, 6, hl, hc);
        r->drawRect(x + w - hl + 3, y - 3, hl, 6, hc);     r->drawRect(x + w - 3, y - 3, 6, hl, hc);
        r->drawRect(x - 3, y + h - 3, hl, 6, hc);          r->drawRect(x - 3, y + h - hl + 3, 6, hl, hc);
        r->drawRect(x + w - hl + 3, y + h - 3, hl, 6, hc); r->drawRect(x + w - 3, y + h - hl + 3, 6, hl, hc);

        // 顶部说明条（按当前编辑对象区分：OCR 识别区域 / 翻译显示区域）
        r->drawRect(0, 0, 1280, 52, tsl::Color(0, 0, 0, 200));
        if (m_isDisplay) {
            r->drawString(L("触摸拖动框选翻译显示区域：框内移动 / 四角缩放 / 空白处重新拉框",
                            "Touch to select translation display region: drag to move, corners to resize, empty area to redraw",
                            "触摸拖动框选翻译显示区域：框内移动 / 四角缩放 / 空白处重新拉框").c_str(),
                          false, 16, 34, 22, tsl::Color(255, 255, 255, 255));
        } else {
            r->drawString(L("触摸拖动框选识别区域：框内移动 / 四角缩放 / 空白处重新拉框",
                            "Touch to select region: drag inside to move, corners to resize, empty area to redraw",
                            "触摸拖动框选识别区域：框内移动 / 四角缩放 / 空白处重新拉框").c_str(),
                          false, 16, 34, 22, tsl::Color(255, 255, 255, 255));
        }

        // 底部状态条
        r->drawRect(0, 720 - 70, 1280, 70, tsl::Color(0, 0, 0, 200));
        const std::string status = m_isDisplay
            ? (m_enabled ? L("显示区域: 开 (自定义框)", "Display region: ON (custom box)", "显示区域: 开 (自定义框)")
                         : L("显示区域: 关 (顶部通栏)", "Display region: OFF (top bar)", "显示区域: 关 (顶部通栏)"))
            : (m_enabled ? L("局部识别: 开", "Region OCR: ON", "局部识别: 开")
                         : L("局部识别: 关 (全屏)", "Region OCR: OFF (full)", "局部识别: 关 (全屏)"));
        char info[256];
        snprintf(info, sizeof(info), "%s   X:%d Y:%d W:%d H:%d", status.c_str(), x, y, w, h);
        r->drawString(info, false, 16, 720 - 42, 22, tsl::Color(0, 255, 120, 255));
        if (m_isDisplay) {
            r->drawString(L("[A] 保存并启用    [B] 取消    [-] 开/关自定义显示区域    （ZL/ZR 宽  X/Y 高  方向键/摇杆 移动）",
                            "[A] Save & enable    [B] Cancel    [-] Toggle custom display region    (ZL/ZR width, X/Y height, D-pad/stick move)",
                            "[A] 保存并启用    [B] 取消    [-] 开/关自定义显示区域    （ZL/ZR 宽  X/Y 高  方向键/摇杆 移动）").c_str(),
                          false, 16, 720 - 12, 20, tsl::Color(200, 200, 200, 255));
        } else {
            r->drawString(L("[A] 保存并启用    [B] 返回    [-] 开/关局部识别    （ZL/ZR 宽  X/Y 高  方向键/摇杆 移动）",
                            "[A] Save & enable    [B] Back    [-] Toggle region OCR    (ZL/ZR width, X/Y height, D-pad/stick move)",
                            "[A] 保存并启用    [B] 返回    [-] 开/关局部识别    （ZL/ZR 宽  X/Y 高  方向键/摇杆 移动）").c_str(),
                          false, 16, 720 - 12, 20, tsl::Color(200, 200, 200, 255));
        }
    }

public:
    RegionEditorGui() {
        m_oldBgAlpha = tsl::defaultBackgroundAlpha;
        tsl::defaultBackgroundAlpha = 0; // 透明画布：游戏画面仍可见
        m_isDisplay = g_editDisplayRegion;
        if (m_isDisplay) {
            m_x = g_config.displayRegion.x;
            m_y = g_config.displayRegion.y;
            m_w = g_config.displayRegion.w;
            m_h = g_config.displayRegion.h;
            m_enabled = g_config.displayRegion.enabled;
        } else {
            m_x = g_config.ocrRegion.x;
            m_y = g_config.ocrRegion.y;
            m_w = g_config.ocrRegion.w;
            m_h = g_config.ocrRegion.h;
            m_enabled = g_config.ocrRegion.enabled;
        }
    }

    ~RegionEditorGui() {
        tsl::defaultBackgroundAlpha = m_oldBgAlpha;
    }

    tsl::elm::Element* createUI() override {
        auto* drawer = new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32, s32, s32, s32) {
            this->drawOverlay(r);
        });
        drawer->setBoundaries(0, 0, 1280, 720);
        return drawer;
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState& touch, HidAnalogStickState lstick, HidAnalogStickState) override {
        // A 保存并启用当前编辑的区域；B 不保存返回；- 切换开关
        if (keysDown & HidNpadButton_A) {
            m_enabled = true;
            commitToConfig();
            tsl::Overlay::get()->close();
            return true;
        }
        if (keysDown & HidNpadButton_B) {
            tsl::Overlay::get()->close();
            return true;
        }
        if (keysDown & HidNpadButton_Minus) {
            m_enabled = !m_enabled;
            commitToConfig();
            return true;
        }

        float x, y, w, h;
        getPx(x, y, w, h);

        // ── 触摸拖动（MoeTranslate CropView 交互）──
        const bool touchNow = (touch.x != 0 || touch.y != 0);
        if (touchNow) {
            const float tx = (float)touch.x, ty = (float)touch.y;
            if (!m_touching) {
                m_touching = true;
                m_drag = DRAG_NONE;
                const float R = 64.0f; // 角点感应半径
                auto nearPt = [&](float cx, float cy) {
                    const float dx = tx - cx, dy = ty - cy;
                    return dx * dx + dy * dy <= R * R;
                };
                if (nearPt(x, y)) m_drag = DRAG_LT;
                else if (nearPt(x + w, y)) m_drag = DRAG_RT;
                else if (nearPt(x, y + h)) m_drag = DRAG_LB;
                else if (nearPt(x + w, y + h)) m_drag = DRAG_RB;
                else if (tx >= x && tx <= x + w && ty >= y && ty <= y + h) {
                    m_drag = DRAG_MOVE;
                    m_moveOffX = tx - x;
                    m_moveOffY = ty - y;
                } else {
                    m_drag = DRAG_NEW;
                    m_newStartX = tx;
                    m_newStartY = ty;
                }
            }

            const float rx = x + w, by = y + h;
            switch (m_drag) {
                case DRAG_MOVE:
                    setPx(tx - m_moveOffX, ty - m_moveOffY, w, h);
                    break;
                case DRAG_LT: { // 拖左上角：右下角固定
                    const float nx = std::min(tx, rx - MIN_SIZE);
                    const float ny = std::min(ty, by - MIN_SIZE);
                    setPx(nx, ny, rx - nx, by - ny);
                    break;
                }
                case DRAG_RT: { // 拖右上角：左下角固定
                    const float nw = std::max(MIN_SIZE, tx - x);
                    const float ny = std::min(ty, by - MIN_SIZE);
                    setPx(x, ny, nw, by - ny);
                    break;
                }
                case DRAG_LB: { // 拖左下角：右上角固定
                    const float nx = std::min(tx, rx - MIN_SIZE);
                    const float nh = std::max(MIN_SIZE, ty - y);
                    setPx(nx, y, rx - nx, nh);
                    break;
                }
                case DRAG_RB: { // 拖右下角：左上角固定
                    const float nw = std::max(MIN_SIZE, tx - x);
                    const float nh = std::max(MIN_SIZE, ty - y);
                    setPx(x, y, nw, nh);
                    break;
                }
                case DRAG_NEW: {
                    const float nx = std::min(m_newStartX, tx);
                    const float ny = std::min(m_newStartY, ty);
                    const float nw = std::max(m_newStartX, tx) - nx;
                    const float nh = std::max(m_newStartY, ty) - ny;
                    if (nw >= MIN_SIZE && nh >= MIN_SIZE) setPx(nx, ny, nw, nh);
                    break;
                }
                default: break;
            }
            return true;
        }
        if (m_touching) {
            m_touching = false;
            m_drag = DRAG_NONE;
            return true;
        }

        // ── 手柄/按键微调（底座模式没有触摸时用）──
        bool changed = false;
        const float sx = (lstick.x < -8000 || lstick.x > 8000) ? (float)lstick.x / 32768.0f : 0.0f;
        const float sy = (lstick.y < -8000 || lstick.y > 8000) ? (float)lstick.y / 32768.0f : 0.0f;

        if (keysHeld & HidNpadButton_Up)    { y -= 3.0f; changed = true; }
        if (keysHeld & HidNpadButton_Down)  { y += 3.0f; changed = true; }
        if (keysHeld & HidNpadButton_Left)  { x -= 3.0f; changed = true; }
        if (keysHeld & HidNpadButton_Right) { x += 3.0f; changed = true; }
        if (sy != 0.0f) { y -= sy * 14.0f; changed = true; }
        if (sx != 0.0f) { x += sx * 14.0f; changed = true; }
        if (keysHeld & HidNpadButton_ZL) { w -= 1.2f; changed = true; }
        if (keysHeld & HidNpadButton_ZR) { w += 1.2f; changed = true; }
        if (keysHeld & HidNpadButton_X)  { h -= 1.2f; changed = true; }
        if (keysHeld & HidNpadButton_Y)  { h += 1.2f; changed = true; }
        if (changed) setPx(x, y, w, h);
        return changed;
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// OVERLAY GİRİŞ NOKTASI
// ═══════════════════════════════════════════════════════════════════════════

void reloadOverlay() {
    tsl::swapTo<TranslateGui>(SwapDepth(10));
}

class TranslateOverlay : public tsl::Overlay {
public:
    void initServices() override {
        HttpClient::init();
        g_config = ConfigManager::load();
    }

    void exitServices() override {
        HttpClient::cleanup();
    }

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        // Menü her açıldığında config.ini dosyasını otomatik olarak tekrar oku!
        g_config = ConfigManager::load();
        ult::useHapticFeedback = false; // Titreşimi tamamen kapat

        return initially<TranslateGui>();
    }
};

// ─── HUD 常驻模式（--hud）：1280x720 全屏透明层 + 顶部译文条，游戏保持可操作 ───
class HudOverlay : public tsl::Overlay {
public:
    void initServices() override {
        diagHeap("hud initServices(before)");
        HttpClient::init();
        g_config = ConfigManager::load();
        diagHeap("hud initServices(after)");
    }

    void exitServices() override {
        diagLog("HUD exitServices enter");
        // 退出时等后台翻译线程收尾再清理 curl，避免线程仍在请求时释放共享状态
        for (int i = 0; i < 400 && g_workerBusy.load(std::memory_order_acquire); i++) {
            svcSleepThread(10'000'000ULL); // 最多等 4 秒
        }
        stopTranslateWorker();
        if (g_workerEventCreated) { eventClose(&g_workerEvent); g_workerEventCreated = false; }
        HttpClient::cleanup();
        diagLog("HUD exitServices done");
    }

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        diagHeap("hud loadInitialGui");
        g_config = ConfigManager::load();
        ult::useHapticFeedback = false;
        tsl::overrideBackButton = true; // B 不再触发 libtesla 的 goBack/关闭 overlay，只能由 [-] 退出
        // HUD 模式禁止任何会隐藏/关闭/重载 overlay 的路径（Home 键、快速启动组合键、边缘滑动），
        // 否则主线程提前退出会让 nx-ovlloader 卸载 NRO，而常驻 worker/后台线程仍在运行，
        // 出现 2168-0001 Instruction Abort + 2347-0004。
        tsl::disableHiding = true;
        ult::useSwipeToOpen = false;
        ult::useLaunchCombos = false;
        g_autoMode = true;
        resetTranslationState();
        g_translating = false;
        return initially<AutoTranslationGui>();
    }
};

// ─── 全屏翻译模式（--fullscreen）：整屏截图交给视觉模型，浅黑遮罩 + 译文按原位绘制 ───
class FullscreenOverlay : public tsl::Overlay {
public:
    void initServices() override {
        diagHeap("fullscreen initServices(before)");
        HttpClient::init();
        g_config = ConfigManager::load();
        diagHeap("fullscreen initServices(after)");
    }

    void exitServices() override {
        HttpClient::cleanup();
        diagLog("fullscreen exitServices done");
    }

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        diagHeap("fullscreen loadInitialGui");
        g_config = ConfigManager::load();
        ult::useHapticFeedback = false;
        tsl::overrideBackButton = true; // B 由 FullscreenGui 自己处理（关闭 overlay）
        tsl::disableHiding = true;
        ult::useSwipeToOpen = false;
        ult::useLaunchCombos = false;
        return initially<FullscreenGui>();
    }
};

// ─── 选区编辑模式（--region）：1280x720 全屏透明层，直接盖在游戏画面上框选 ───
class RegionEditorOverlay : public tsl::Overlay {
public:
    void initServices() override {
        g_config = ConfigManager::load();
    }

    void exitServices() override {}

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        g_config = ConfigManager::load();
        ult::useHapticFeedback = false;
        tsl::overrideBackButton = true; // B 由 RegionEditorGui 自己处理（取消并关闭编辑层）
        return initially<RegionEditorGui>();
    }
};

int main(int argc, char **argv) {
    ult::useHapticFeedback = false;
    g_diagStartTick = svcGetSystemTick();
    g_selfOverlayPath = resolveSelfOverlayPath(argc, argv);

    bool hudMode = false, regionMode = false, displayRegionMode = false, fullscreenMode = false, webConfigMode = false;
    for (int i = 0; i < argc; i++) {
        if (!argv[i]) continue;
        if (strcmp(argv[i], "--hud") == 0) hudMode = true;
        else if (strcmp(argv[i], "--region") == 0) regionMode = true;
        else if (strcmp(argv[i], "--displayregion") == 0) displayRegionMode = true;
        else if (strcmp(argv[i], "--fullscreen") == 0) fullscreenMode = true;
        else if (strcmp(argv[i], "--webconfig") == 0) webConfigMode = true;
    }

    // 启动诊断：追加写 diag 文件（超过 512KB 轮转为 .old），保留上一次崩溃前的最后日志便于定位
    {
        static const char* kDiagPath = "sdmc:/switch/TranslateNX_diag.txt";
        if (FILE* chk = fopen(kDiagPath, "rb")) {
            fseek(chk, 0, SEEK_END);
            long sz = ftell(chk);
            fclose(chk);
            if (sz > 512 * 1024) {
                remove("sdmc:/switch/TranslateNX_diag.old.txt");
                rename(kDiagPath, "sdmc:/switch/TranslateNX_diag.old.txt");
            }
        }
        if (FILE* df = fopen(kDiagPath, "a")) {
            fprintf(df, "=== launch ===\nargc=%d hud=%d region=%d display=%d fs=%d web=%d self=%s\n",
                    argc, (int)hudMode, (int)regionMode, (int)displayRegionMode, (int)fullscreenMode, (int)webConfigMode, g_selfOverlayPath.c_str());
            for (int i = 0; i < argc && i < 12; i++) {
                fprintf(df, "argv[%d]=%s\n", i, argv[i] ? argv[i] : "(null)");
            }
            fclose(df);
        }
    }
    diagLog("main entered");

    if (hudMode || regionMode || displayRegionMode || fullscreenMode || webConfigMode) {
        // 全屏透明画布：顶部译文条 / 选区框 / 配置页覆盖整个 1280x720 游戏画面（默认画布只有 448x720 侧栏）
        ult::DefaultFramebufferWidth = 1280;
        ult::DefaultFramebufferHeight = 720;
        // 关掉 libtesla 内置的「按 B = 返回/关闭 overlay」逻辑（tesla.hpp 中 overrideBackButton 分支）：
        // HUD 模式里 B 交给游戏，区域编辑模式里 B 只由 RegionEditorGui 自己处理。
        tsl::overrideBackButton = true;
        if (webConfigMode) {
            const int wcRc = tsl::loop<WebConfigOverlay>(argc, argv);
            diagLog("WEBCONFIG loop returned rc=%d", wcRc);
            return wcRc;
        }
        if (fullscreenMode) {
            const int fsRc = tsl::loop<FullscreenOverlay>(argc, argv);
            diagLog("FULLSCREEN loop returned rc=%d", fsRc);
            return fsRc;
        }
        if (regionMode || displayRegionMode) {
            g_editDisplayRegion = displayRegionMode;
            return tsl::loop<RegionEditorOverlay>(argc, argv);
        }
        const int hudRc = tsl::loop<HudOverlay>(argc, argv);
        diagLog("HUD loop returned rc=%d", hudRc);
        return hudRc;
    }

    return tsl::loop<TranslateOverlay>(argc, argv);
}
