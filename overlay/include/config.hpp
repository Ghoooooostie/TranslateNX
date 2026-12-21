#pragma once
#include <string>
#include <cstdint>
#include <switch.h>

enum class OcrApi {
    OcrSpace,
    GoogleVision,
    OpenAiVision,
    MoeTranslate
};

enum class TranslateApi {
    MyMemory,
    DeepL,
    GoogleCloud,
    OpenAiTranslate
};

// 全屏（全局）翻译使用的视觉模型来源：
//   Custom       = 使用 fullscreen_* 这组独立的“其他接口 / 自定义 API”配置
//   OpenAiVision = 使用 openai_vision_* / openai_model 这组 OpenAI 兼容视觉模型配置
enum class FullscreenApiSource {
    Custom,
    OpenAiVision
};

// OCR 识别区域（归一化坐标 0..1，相对 1280x720 整图）
// 默认识别最底部的对话框区域
struct OcrRegion {
    float x = 0.0f;   // 左  0..1
    float y = 0.55f;  // 上  0..1（默认底部对话框起始处）
    float w = 1.0f;   // 宽  0..1
    float h = 0.45f;  // 高  0..1（覆盖下方文字块 + はい/いいえ 按钮区）

    bool enabled = false;  // 默认全屏识别；开启后只识别指定局部区域

    // 把归一化区域转成整图像素矩形（srcW=1280, srcH=720）
    void toPixels(int srcW, int srcH, int& outX, int& outY, int& outW, int& outH) const {
        outX = (int)(x * srcW);
        outY = (int)(y * srcH);
        outW = (int)(w * srcW);
        outH = (int)(h * srcH);
        if (outX < 0) outX = 0;
        if (outY < 0) outY = 0;
        if (outX + outW > srcW) outW = srcW - outX;
        if (outY + outH > srcH) outH = srcH - outY;
        if (outW < 1) outW = 1;
        if (outH < 1) outH = 1;
    }
};

// 翻译显示区域（HUD 译文绘制区域；默认关闭 = 顶部通栏自动高度）
struct DisplayRegion {
    float x = 0.0f;     // 左  0..1
    float y = 0.0f;     // 上  0..1
    float w = 1.0f;     // 宽  0..1
    float h = 0.28f;    // 高  0..1

    bool  enabled = false;  // false → 沿用旧的顶部通栏模式
};

struct Config {
    OcrApi        ocrApi       = OcrApi::OcrSpace;
    TranslateApi  translateApi = TranslateApi::MyMemory;
    std::string   srcLang      = "ja";      // kaynak dil (ja, en, ...)
    std::string   dstLang      = "tr";      // hedef dil
    std::string   uiLang       = "tr";      // arayüz dili (tr, en)
    
    std::string   ocrApiKey;                // OCR.space
    std::string   visionApiKey;             // Google Vision
    std::string   moeOcrBaseUrl;             // MoeTranslate 手机局域网 OCR 服务地址

    // OpenAI 兼容视觉模型 (OCR 用，独立 key/base)
    std::string   openaiVisionApiKey;       // 视觉模型 Bearer token (sk-...)
    std::string   openaiVisionBaseUrl;      // 视觉模型基址, 如 https://api.openai.com/v1
    std::string   openaiModel;              // 视觉模型名 (OCR 用), 如 gpt-4o / 自建模型

    // OpenAI 兼容翻译模型 (独立 key/base)
    std::string   openaiTransApiKey;        // 翻译模型 Bearer token (sk-...)
    std::string   openaiTransBaseUrl;       // 翻译模型基址, 如 https://api.openai.com/v1
    std::string   openaiTransModel;         // 翻译模型名, 如 gpt-4o-mini / 自建模型

    // 全屏翻译（视觉模型：整图 → 译文+坐标）独立 API；留空时回退到上面的视觉(OCR)模型配置
    std::string   fullscreenApiKey;         // 全屏翻译 Bearer token
    std::string   fullscreenBaseUrl;        // 全屏翻译接口基址, 如 https://api.siliconflow.cn/v1
    std::string   fullscreenModel;          // 视觉模型名, 如 Qwen/Qwen3-VL-32B-Instruct
    int           fullscreenDim = 6;        // 全屏浅黑遮罩不透明度（RGBA4444 alpha 0..12，默认 6≈40%）
    bool          fullscreenDisableThinking = true; // 关闭模型深度思考（WorkBuddy 本地网关支持，可显著提速）
    bool          fullscreenAutoRefresh = true; // 全屏模式自动监测画面变化并重新翻译
    FullscreenApiSource fullscreenApiSource = FullscreenApiSource::Custom; // 全局翻译选 OpenAI 视觉模型还是其他接口
    bool          fullscreenOcrMode = true; // 全屏走 OCR 分块 + 预翻译 + 文本翻译（关掉则视觉模型整图直译）

    // 内置预翻译（本地译文库，流式扫描不占内存）：OCR 原文先查库，命中直接用库译文
    bool          pretranslateEnabled = true;
    std::string   pretranslatePath = "sdmc:/switch/TranslateNX/pretranslate"; // 文件或目录（.json/.tsv）
    int           pretranslateThreshold = 70; // 模糊匹配最低相似度 0..100（100=仅精确）
    
    std::string   deeplApiKey;              // DeepL
    std::string   googleTransApiKey;        // Google Cloud Translate

    // OCR 识别区域（默认识别最底部对话框）
    OcrRegion     ocrRegion;

    // 翻译显示区域（框选 HUD 译文显示位置；默认关闭=顶部通栏）
    DisplayRegion displayRegion;

    // HUD（边玩边翻译常驻顶栏）显示设置
    int           hudFontSize = 26;    // 顶栏字号（14..44）
    bool          hudBarBg    = true;  // 是否绘制黑色背景框（关掉后背景全透明）
    bool          hudTextShadow = false; // 背景框关掉时是否给文字叠一层黑色阴影（默认关）
    // 空译文宽限期（毫秒）：手机偶发返回空译文时，保留上一条译文的时长。
    // 0 = 永不自动清空（一直保留上一条，直到收到新的非空译文）；否则 1000..60000。
    int           hudEmptyGraceMs = 8000;

    // 退出自动翻译（HUD）的组合键位掩码（HidNpadButton 位或）。
    // 在设置页「退出组合键」里按 A 进入录制后按键修改；默认 [-] + L + R。
    u64           hudExitCombo = HidNpadButton_Minus | HidNpadButton_L | HidNpadButton_R;

    // Auto(HUD) <-> Fullscreen switch combos (configurable in settings / web page)
    u64           hudSwitchCombo = HidNpadButton_Minus;
    u64           fullscreenSwitchCombo = HidNpadButton_Minus;
};

// SD:/config/translate/config.ini
namespace ConfigManager {
    Config load();
    void   save(const Config& cfg);

    // Switch'in kendi sanal klavyesini açar, kullanıcıdan string alır
    // title: Klavye üstünde gösterilecek başlık
    // out:   Kullanıcının girdiği string (çıktı)
    // Dönüş: true → kullanıcı OK'ladı, false → iptal
    bool promptKeyboard(const char* title, std::string& out);
}
