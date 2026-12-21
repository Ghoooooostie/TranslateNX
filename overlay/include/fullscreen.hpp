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
}
