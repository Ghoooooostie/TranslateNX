#pragma once
#include <string>
#include <vector>
#include <functional>

struct HttpResponse {
    long        statusCode = 0;
    std::string body;
    std::string errorStr;
    bool        ok() const { return statusCode >= 200 && statusCode < 300; }
};

namespace HttpClient {
    // İlk çağrıda curl_global_init yapar (uygulama başında bir kez çağır)
    void init();
    void cleanup();

    // Senkron POST — body: JSON string veya base64 vb.
    // headers: "Key: Value" formatında ek başlıklar
    // timeoutSec: curl 超时（秒），默认 45；整屏视觉模型请求可传更大值
    HttpResponse post(const std::string& url,
                      const std::string& body,
                      const std::vector<std::string>& headers = {},
                      long timeoutSec = 45L,
                      int retries = 2);

    // 裸二进制 POST（手机 OCR API 使用）
    HttpResponse postBinary(const std::string& url,
                            const std::vector<uint8_t>& body,
                            const std::vector<std::string>& headers = {});

    // Senkron GET
    HttpResponse get(const std::string& url,
                     const std::vector<std::string>& headers = {});

    // Stream download to file (online pre-translation zip; not loaded into RAM)
    bool downloadToFile(const std::string& url,
                        const std::string& destPath,
                        std::string& err,
                        long timeoutSec = 300L,
                        long long maxBytes = 150LL * 1024 * 1024);

    // Multipart form POST (OCR.space için)
    HttpResponse postMultipart(const std::string& url,
                               const std::vector<uint8_t>& fileData,
                               const std::string& fieldName,
                               const std::string& filename,
                               const std::vector<std::pair<std::string,std::string>>& extraFields = {},
                               const std::vector<std::string>& headers = {});
}
