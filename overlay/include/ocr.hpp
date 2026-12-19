#pragma once
#include <string>
#include <vector>

struct OcrWord {
    std::string text;
    // normalised koordinatlar [0..1]
    float x = 0, y = 0, w = 0, h = 0;
};

struct OcrResult {
    bool              success = false;
    std::string       fullText;          // tüm metin (çeviri için)
    std::string       translatedText;     // 手机 OCR API 已完成的译文
    std::vector<OcrWord> words;          // kelime bazlı (ileride koordinat overlay için)
    std::string       errorMsg;
};

namespace Ocr {
    OcrResult runOcrSpace(std::vector<uint8_t> jpegData,
                      const std::string& apiKey = "",
                      const std::string& lang = "jpn");

    OcrResult runGoogleVision(std::vector<uint8_t> jpegData,
                         const std::string& apiKey,
                         const std::string& lang = "ja");

    // 调用 MoeTranslate 手机局域网 OCR/翻译服务，直接上传 JPEG 裸字节。
    OcrResult runMoeTranslate(std::vector<uint8_t> jpegData,
                         const std::string& baseUrl);

    OcrResult runOpenAiVision(std::vector<uint8_t> jpegData,
                          const std::string& apiKey,
                          const std::string& baseUrl,
                          const std::string& model,
                          const std::string& lang = "ja");
}
