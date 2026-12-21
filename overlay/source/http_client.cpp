#include "http_client.hpp"
#include <curl/curl.h>
#include <cstring>
#include <cstdio>
#include <switch.h>

#include <cJSON.h>

// ─── Yardımcı: libcurl veri callback ──────────────────────────────────────
static size_t writeCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* str = static_cast<std::string*>(userdata);
    str->append(ptr, size * nmemb);
    return size * nmemb;
}

static size_t fileWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    FILE* f = static_cast<FILE*>(userdata);
    if (!f) return 0;
    return fwrite(ptr, size, nmemb, f);
}

// ─── Ortak curl handle yapılandırması ─────────────────────────────────────
static void configureCurl(CURL* curl, const std::string& url,
                           const std::vector<std::string>& headers,
                           std::string& responseBody,
                           curl_slist*& headerList,
                           long timeoutSec = 45L) {
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseBody);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);   // 默认 45 秒超时（OCR.space 等）
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    // SSL — Sertifika doğrulamasını kapatıyoruz
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    for (const auto& h : headers) {
        headerList = curl_slist_append(headerList, h.c_str());
    }
    if (headerList) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);
    }
}

namespace HttpClient {

void init() {
    // 8MB overlay 堆很紧张：libnx 默认 SocketInitConfig 会从堆里划走约 2.1MB 传输内存
    // （(0x40000+0x40000+0x2400+0xA500) 页对齐 × sb_efficiency 4）。
    // 本应用只发小的 OCR 裁剪图和收少量 JSON，改用小缓冲（传输内存约 180KB），省出约 2MB。
    static const SocketInitConfig kSmallSockCfg = {
        .tcp_tx_buf_size     = 0x8000,
        .tcp_rx_buf_size     = 0x8000,
        .tcp_tx_buf_max_size = 0x10000,
        .tcp_rx_buf_max_size = 0x10000,
        .udp_tx_buf_size     = 0x2400,
        .udp_rx_buf_size     = 0xA500,
        .sb_efficiency       = 1,
        .num_bsd_sessions    = 1,
        .bsd_service_type    = BsdServiceType_User,
    };
    socketInitialize(&kSmallSockCfg);
    curl_global_init(CURL_GLOBAL_ALL);
}

void cleanup() {
    curl_global_cleanup();
    socketExit();
}

HttpResponse post(const std::string& url,
                  const std::string& body,
                  const std::vector<std::string>& headers,
                  long timeoutSec,
                  int retries) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) return resp;

    curl_slist* headerList = nullptr;
    configureCurl(curl, url, headers, resp.body, headerList, timeoutSec);

    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());

    CURLcode res;
    int retriesLeft = retries;
    while (retriesLeft >= 0) {
        res = curl_easy_perform(curl);
        if (res == CURLE_OK) break;
        if (retriesLeft > 0) svcSleepThread(500000000ull);
        retriesLeft--;
    }

    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.statusCode);
    } else {
        resp.errorStr = curl_easy_strerror(res);
    }

    if (headerList) curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse postBinary(const std::string& url,
                            const std::vector<uint8_t>& body,
                            const std::vector<std::string>& headers) {
    HttpResponse resp;
    // HUD 自动翻译每秒请求一次：复用同一个 CURL 句柄（保留连接/DNS 缓存），
    // 避免每轮 curl_easy_init/cleanup 造成大量小块分配与堆碎片。
    static CURL* s_reusableCurl = nullptr;
    if (!s_reusableCurl) s_reusableCurl = curl_easy_init();
    CURL* curl = s_reusableCurl;
    if (!curl) return resp;
    curl_easy_reset(curl);

    curl_slist* headerList = nullptr;
    configureCurl(curl, url, headers, resp.body, headerList);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, reinterpret_cast<const char*>(body.data()));
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);

    CURLcode res;
    int retries = 2;
    while (retries >= 0) {
        res = curl_easy_perform(curl);
        if (res == CURLE_OK) break;
        if (retries > 0) svcSleepThread(500000000ull);
        retries--;
    }

    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.statusCode);
    } else {
        resp.errorStr = curl_easy_strerror(res);
    }

    if (headerList) curl_slist_free_all(headerList);
    // 不 cleanup：句柄常驻，下一轮 curl_easy_reset 复用（保留活连接）
    return resp;
}

HttpResponse get(const std::string& url,
                 const std::vector<std::string>& headers) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) return resp;

    curl_slist* headerList = nullptr;
    configureCurl(curl, url, headers, resp.body, headerList);

    CURLcode res;
    int retries = 2;
    while (retries >= 0) {
        res = curl_easy_perform(curl);
        if (res == CURLE_OK) break;
        if (retries > 0) svcSleepThread(500000000ull);
        retries--;
    }

    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.statusCode);
    } else {
        resp.errorStr = curl_easy_strerror(res);
    }

    if (headerList) curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);
    return resp;
}

bool downloadToFile(const std::string& url,
                    const std::string& destPath,
                    std::string& err,
                    long timeoutSec,
                    long long maxBytes) {
    err.clear();
    FILE* f = fopen(destPath.c_str(), "wb");
    if (!f) { err = "cannot open destination file"; return false; }
    CURL* curl = curl_easy_init();
    if (!curl) { fclose(f); err = "curl init failed"; return false; }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fileWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)maxBytes);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "TranslateNX/1.6");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    fclose(f);
    if (res != CURLE_OK) {
        err = curl_easy_strerror(res);
        remove(destPath.c_str());
        return false;
    }
    if (code < 200 || code >= 300) {
        err = "HTTP " + std::to_string(code);
        remove(destPath.c_str());
        return false;
    }
    return true;
}

HttpResponse postMultipart(const std::string& url,
                            const std::vector<uint8_t>& fileData,
                            const std::string& fieldName,
                            const std::string& filename,
                            const std::vector<std::pair<std::string,std::string>>& extraFields,
                            const std::vector<std::string>& headers) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) return resp;

    curl_mime* form = curl_mime_init(curl);

    // Dosya alanı
    curl_mimepart* part = curl_mime_addpart(form);
    curl_mime_name(part, fieldName.c_str());
    curl_mime_filename(part, filename.c_str());
    curl_mime_data(part, reinterpret_cast<const char*>(fileData.data()), fileData.size());
    curl_mime_type(part, "image/jpeg");

    // Ekstra text alanları
    for (const auto& [k, v] : extraFields) {
        curl_mimepart* ep = curl_mime_addpart(form);
        curl_mime_name(ep, k.c_str());
        curl_mime_data(ep, v.c_str(), CURL_ZERO_TERMINATED);
    }

    curl_slist* headerList = nullptr;
    configureCurl(curl, url, headers, resp.body, headerList);

    // configureCurl 45L timeout ayarlıyor, multipart için 60L yapıyoruz (OCR.space yoğun)
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, form);

    CURLcode res;
    int retries = 2;
    while (retries >= 0) {
        res = curl_easy_perform(curl);
        if (res == CURLE_OK) break;
        if (retries > 0) svcSleepThread(500000000ull);
        retries--;
    }

    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.statusCode);
    } else {
        resp.errorStr = curl_easy_strerror(res);
    }

    if (headerList) curl_slist_free_all(headerList);
    curl_mime_free(form);
    curl_easy_cleanup(curl);
    return resp;
}

} // namespace HttpClient
