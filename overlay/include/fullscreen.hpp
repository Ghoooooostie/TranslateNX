#pragma once
#include <string>
#include <vector>
#include <cstdint>

// 全屏翻译：视觉大模型一次性完成 OCR + 翻译 + 位置定位。
// 模型返回的每个条目对应画面上一块原文，坐标是相对 1280x720 整图归一化的 0..1。
struct FullscreenItem {
    std::string text;          // 译文（绘制用）
    float x = 0.0f;            // 左  0..1
    float y = 0.0f;            // 上  0..1
    float w = 0.0f;            // 宽  0..1
    float h = 0.0f;            // 高  0..1
};

struct FullscreenResult {
    bool        success = false;
    std::vector<FullscreenItem> items;
    std::string errorMsg;
    std::string rawReply;      // 模型原始文本（截断，仅诊断日志用）
};

// OCR 分块（不翻译）：每块只返回原文和原文字框，供内置预翻译查库后再分块翻译。
struct FullscreenBlock {
    std::string source;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

struct FullscreenOcrResult {
    bool        success = false;
    std::vector<FullscreenBlock> blocks;
    std::string errorMsg;
    std::string rawReply;
};

struct FullscreenTextResult {
    bool        success = false;
    std::vector<std::string> translations;
    std::string errorMsg;
};

namespace Fullscreen {
    // 把整张 1280x720 截图发给 OpenAI 兼容视觉模型（chat/completions + image_url data URI），
    // 要求模型返回 {"items":[{"text":译文,"x":..,"y":..,"w":..,"h":..}]}。
    // jpegData 按值传入，base64 拼进请求体后会立即释放。
    FullscreenResult runOpenAiVisionTranslate(std::vector<uint8_t> jpegData,
                                              const std::string& apiKey,
                                              const std::string& baseUrl,
                                              const std::string& model,
                                              const std::string& srcLang,
                                              const std::string& dstLang,
                                              bool disableThinking = true);

    // 整图 OCR：只识别原文和文字框，不做翻译。
    FullscreenOcrResult runOpenAiVisionOcr(std::vector<uint8_t> jpegData,
                                           const std::string& apiKey,
                                           const std::string& baseUrl,
                                           const std::string& model,
                                           const std::string& srcLang,
                                           bool disableThinking = true);

    // 批量文本翻译：按行翻译，返回与输入一一对应的译文数组。
    FullscreenTextResult translateTexts(const std::vector<std::string>& lines,
                                        const std::string& apiKey,
                                        const std::string& baseUrl,
                                        const std::string& model,
                                        const std::string& srcLang,
                                        const std::string& dstLang,
                                        bool disableThinking = true);
}
