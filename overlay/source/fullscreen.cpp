#include "fullscreen.hpp"
#include "http_client.hpp"
#include <switch.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <cJSON.h>

// ─── JSON 字符串转义（只用于我们自己的 prompt / model 字段）─────────────────
static std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    return out;
}

static std::string trimCopy(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

// 按 UTF-8 码点截断，避免切坏多字节字符
static std::string truncUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
    return s.substr(0, cut);
}

static std::string langName(const std::string& code, bool forTarget) {
    if (code == "JA") return forTarget ? "Japanese" : "Japanese";
    if (code == "ZH") return "Chinese (Simplified)";
    if (code == "EN") return "English";
    if (code == "TR") return "Turkish";
    if (code == "KO") return "Korean";
    if (code == "DE") return "German";
    if (code == "FR") return "French";
    if (code == "ES") return "Spanish";
    if (code == "IT") return "Italian";
    if (code == "RU") return "Russian";
    if (code.empty()) return "auto-detected";
    return code;
}

namespace Fullscreen {

FullscreenResult runOpenAiVisionTranslate(std::vector<uint8_t> jpegData,
                                          const std::string& apiKey,
                                          const std::string& baseUrl,
                                          const std::string& model,
                                          const std::string& srcLang,
                                          const std::string& dstLang,
                                          bool disableThinking) {
    FullscreenResult result;
    if (jpegData.empty()) {
        result.errorMsg = "全屏翻译: 截图为空";
        return result;
    }
    if (apiKey.empty() || baseUrl.empty() || model.empty()) {
        result.errorMsg = "全屏翻译: API Key / Base URL / Model 未填写（设置 → API 配置）";
        return result;
    }

    const std::string srcName = langName(srcLang, false);
    const std::string dstName = langName(dstLang, true);

    // 提示词：要求严格 JSON、坐标归一化 0..1、每块原文一个条目
    std::string prompt;
    prompt.reserve(1200);
    prompt += "You are a game screen translator. The attached image is a full 1280x720 screenshot of a game. ";
    prompt += "Find every visible text block on the screen (dialogue, choices, menus, buttons, labels, signs) and translate it from ";
    prompt += srcName;
    prompt += " into ";
    prompt += dstName;
    prompt += ". ";
    prompt += "Return ONLY a JSON object, with no markdown fences and no explanation, in exactly this shape:\n";
    prompt += "{\"items\":[{\"text\":\"translated text\",\"x\":0.123,\"y\":0.456,\"w\":0.500,\"h\":0.080}]}\n";
    prompt += "Field rules: \"text\" is the translation only (no original text, no notes); ";
    prompt += "\"x\",\"y\" are the left and top of the ORIGINAL text block's bounding box, \"w\",\"h\" are its width and height, ";
    prompt += "all normalized to 0..1 of the whole image (x/w relative to image width 1280, y/h relative to image height 720; 0,0 is the top-left corner). ";
    prompt += "Give the tight bounding box of each original text block, use 3 decimal places. ";
    prompt += "One item per separate text block; never merge separate blocks or separate dialogue lines into one item. ";
    prompt += "Keep each translation concise enough to fit inside its own box. ";
    prompt += "Skip text that is already in ";
    prompt += dstName;
    prompt += ". If there is no text to translate, return {\"items\":[]}.";

    // 直接拼请求体（不经过 cJSON 建树/序列化，避免整图 base64 被复制多份撑爆 8MB 堆）
    const size_t b64Len = ((jpegData.size() + 2) / 3) * 4;
    const std::string escPrompt = jsonEscape(prompt);
    const std::string escModel  = jsonEscape(model);

    std::string body;
    body.reserve(512 + escPrompt.size() + escModel.size() + b64Len);
    body += "{\"model\":\"";
    body += escModel;
    body += "\"";
    // WorkBuddy 本地网关（wb2api）：不关思考时 deepseek-v4.1-flash 会先生成 2000~7000 个思考 token，
    // 实测 9~29 秒；加 thinking:disabled 后约 1.6 秒。
    if (disableThinking) body += ",\"thinking\":{\"type\":\"disabled\"}";
    body += ",\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"";
    body += escPrompt;
    body += "\"},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,";

    static const char* b64chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t n = jpegData.size();
    const uint8_t* p = jpegData.data();
    for (size_t i = 0; i < n; i += 3) {
        uint32_t val = ((uint32_t)p[i]) << 16;
        if (i + 1 < n) val |= ((uint32_t)p[i + 1]) << 8;
        if (i + 2 < n) val |= p[i + 2];
        body += b64chars[(val >> 18) & 0x3F];
        body += b64chars[(val >> 12) & 0x3F];
        body += (i + 1 < n) ? b64chars[(val >> 6) & 0x3F] : '=';
        body += (i + 2 < n) ? b64chars[val & 0x3F] : '=';
    }
    // JPEG 原始缓冲先释放，再拼尾部
    jpegData.clear();
    jpegData.shrink_to_fit();
    body += "\"}}]}]}";

    std::string url = baseUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";

    // 整屏视觉翻译最长等 60 秒；不重试（否则每次超时重试×3 会把 overlay 卡住几分钟）
    HttpResponse resp = HttpClient::post(url, body, {
        "Content-Type: application/json",
        "Authorization: Bearer " + apiKey
    }, 60L, 0);

    // 请求体占用的大块内存立即释放，再解析响应
    body.clear();
    body.shrink_to_fit();

    if (!resp.ok()) {
        if (resp.statusCode == 0) {
            result.errorMsg = "全屏翻译: 连接失败 — " + resp.errorStr;
        } else if (resp.statusCode == 401) {
            result.errorMsg = "全屏翻译: 认证失败 (HTTP 401) — API Key 无效";
        } else if (resp.statusCode == 403) {
            result.errorMsg = "全屏翻译: 访问被拒 (HTTP 403) — 无权限/余额不足";
        } else if (resp.statusCode == 404) {
            result.errorMsg = "全屏翻译: 模型不存在 (HTTP 404) — Base URL / 模型名不对";
        } else if (resp.statusCode == 429) {
            result.errorMsg = "全屏翻译: 请求过多 (HTTP 429) — 限流/额度不足";
        } else if (resp.statusCode == 400) {
            result.errorMsg = "全屏翻译: 请求被拒 (HTTP 400) — 模型可能不支持图片输入";
        } else if (resp.statusCode == 500) {
            result.errorMsg = "全屏翻译: 服务器错误 (HTTP 500)";
        } else {
            result.errorMsg = "全屏翻译: HTTP " + std::to_string(resp.statusCode);
        }
        return result;
    }

    // ─── 解析 OpenAI 兼容响应 ─────────────────────────────────────────────
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (!root) {
        result.errorMsg = "全屏翻译: 响应不是合法 JSON";
        return result;
    }
    std::string content;
    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0) {
        cJSON* ch = cJSON_GetArrayItem(choices, 0);
        cJSON* msg = cJSON_GetObjectItem(ch, "message");
        if (msg) {
            cJSON* c = cJSON_GetObjectItem(msg, "content");
            if (cJSON_IsString(c) && c->valuestring) {
                content = c->valuestring;
            } else if (cJSON_IsArray(c)) {
                // 少数服务商把 content 拆成 [{type:"text", text:"..."}] 数组
                int cnt = cJSON_GetArraySize(c);
                for (int i = 0; i < cnt; ++i) {
                    cJSON* part = cJSON_GetArrayItem(c, i);
                    cJSON* t = cJSON_GetObjectItem(part, "text");
                    if (cJSON_IsString(t) && t->valuestring) content += t->valuestring;
                }
            }
        }
    }
    if (content.empty()) {
        cJSON* err = cJSON_GetObjectItem(root, "error");
        if (err) {
            cJSON* m = cJSON_GetObjectItem(err, "message");
            if (cJSON_IsString(m) && m->valuestring) result.errorMsg = "全屏翻译: " + std::string(m->valuestring);
            else result.errorMsg = "全屏翻译: 模型返回为空";
        } else {
            result.errorMsg = "全屏翻译: 模型返回为空";
        }
        cJSON_Delete(root);
        return result;
    }
    cJSON_Delete(root);

    result.rawReply = truncUtf8(content, 240);
    const std::string rawContent = content; // 保留原串，后面剥离代码块用

    // 剥离 ```json ... ``` 或前后说明文字：取第一个 '{' 到最后一个 '}'（或数组 [ ... ]）
    size_t b = rawContent.find_first_of("{[");
    size_t e = rawContent.find_last_of("}]");
    if (b == std::string::npos || e == std::string::npos || e <= b) {
        result.errorMsg = "全屏翻译: 模型没有返回 JSON — " + truncUtf8(trimCopy(rawContent), 80);
        return result;
    }
    std::string jsonPart = rawContent.substr(b, e - b + 1);

    cJSON* jr = cJSON_Parse(jsonPart.c_str());
    if (!jr) {
        result.errorMsg = "全屏翻译: 模型返回的 JSON 无法解析 — " + truncUtf8(trimCopy(jsonPart), 80);
        return result;
    }

    cJSON* itemsArr = nullptr;
    if (cJSON_IsArray(jr)) {
        itemsArr = jr;
    } else {
        itemsArr = cJSON_GetObjectItem(jr, "items");
        if (!cJSON_IsArray(itemsArr)) itemsArr = cJSON_GetObjectItem(jr, "blocks");
        if (!cJSON_IsArray(itemsArr)) itemsArr = cJSON_GetObjectItem(jr, "translations");
    }

    if (!cJSON_IsArray(itemsArr)) {
        cJSON_Delete(jr);
        result.errorMsg = "全屏翻译: JSON 里没有 items 数组 — " + truncUtf8(trimCopy(jsonPart), 80);
        return result;
    }

    const int count = cJSON_GetArraySize(itemsArr);
    constexpr int kMaxItems = 64;
    for (int i = 0; i < count && (int)result.items.size() < kMaxItems; ++i) {
        cJSON* o = cJSON_GetArrayItem(itemsArr, i);
        if (!o || !cJSON_IsObject(o)) continue;

        // 译文字段：优先 translation / translated / target，其次 text
        std::string txt;
        const char* textKeys[] = {"translation", "translated", "target", "text"};
        for (const char* k : textKeys) {
            cJSON* t = cJSON_GetObjectItem(o, k);
            if (cJSON_IsString(t) && t->valuestring) {
                txt = trimCopy(t->valuestring);
                if (!txt.empty()) break;
            }
        }
        if (txt.empty()) continue;
        txt = truncUtf8(txt, 240);

        // 坐标：优先 x/y/w/h 四个数字；没有则尝试 bbox:[x0,y0,x1,y1]
        float x = 0, y = 0, w = 0, h = 0;
        cJSON* jx = cJSON_GetObjectItem(o, "x");
        cJSON* jy = cJSON_GetObjectItem(o, "y");
        cJSON* jw = cJSON_GetObjectItem(o, "w");
        cJSON* jh = cJSON_GetObjectItem(o, "h");
        if (cJSON_IsNumber(jx) && cJSON_IsNumber(jy) && cJSON_IsNumber(jw) && cJSON_IsNumber(jh)) {
            x = (float)jx->valuedouble; y = (float)jy->valuedouble;
            w = (float)jw->valuedouble; h = (float)jh->valuedouble;
        } else {
            cJSON* bb = cJSON_GetObjectItem(o, "bbox");
            if (cJSON_IsArray(bb) && cJSON_GetArraySize(bb) >= 4) {
                cJSON* a0 = cJSON_GetArrayItem(bb, 0);
                cJSON* a1 = cJSON_GetArrayItem(bb, 1);
                cJSON* a2 = cJSON_GetArrayItem(bb, 2);
                cJSON* a3 = cJSON_GetArrayItem(bb, 3);
                if (cJSON_IsNumber(a0) && cJSON_IsNumber(a1) && cJSON_IsNumber(a2) && cJSON_IsNumber(a3)) {
                    float x0 = (float)a0->valuedouble, y0 = (float)a1->valuedouble;
                    float x1 = (float)a2->valuedouble, y1 = (float)a3->valuedouble;
                    x = x0; y = y0; w = x1 - x0; h = y1 - y0;
                }
            } else {
                continue; // 没有坐标的条目没法按原位置显示
            }
        }

        // 容错：模型若给 0..100 或 0..1000 坐标，按最大值推断比例并归一化
        float maxv = std::max(std::max(std::fabs(x), std::fabs(y)), std::max(std::fabs(x + w), std::fabs(y + h)));
        if (maxv > 2.0f) {
            float scale = (maxv <= 100.0f) ? 100.0f : 1000.0f;
            x /= scale; y /= scale; w /= scale; h /= scale;
        }
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }

        // 夹到屏幕内
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x > 1) x = 1;
        if (y > 1) y = 1;
        if (w > 1 - x) w = 1 - x;
        if (h > 1 - y) h = 1 - y;
        if (w < 0.004f || h < 0.006f) continue;

        FullscreenItem it;
        it.text = std::move(txt);
        it.x = x; it.y = y; it.w = w; it.h = h;
        result.items.push_back(std::move(it));
    }
    cJSON_Delete(jr);

    result.success = true;
    return result;
}

// ─── HTTP helpers for OCR blocks and batched text translation ────────────────
static std::string httpErrorText(const HttpResponse& resp, const char* prefix) {
    std::string out = prefix;
    if (resp.statusCode == 0) out += ": \u8fde\u63a5\u5931\u8d25 - " + resp.errorStr;
    else if (resp.statusCode == 401) out += ": \u8ba4\u8bc1\u5931\u8d25 (HTTP 401)";
    else if (resp.statusCode == 403) out += ": \u8bbf\u95ee\u88ab\u62d2 (HTTP 403)";
    else if (resp.statusCode == 404) out += ": \u6a21\u578b\u4e0d\u5b58\u5728 (HTTP 404)";
    else if (resp.statusCode == 429) out += ": \u8bf7\u6c42\u8fc7\u591a (HTTP 429)";
    else if (resp.statusCode == 400) out += ": \u8bf7\u6c42\u88ab\u62d2 (HTTP 400)";
    else if (resp.statusCode == 500) out += ": \u670d\u52a1\u5668\u9519\u8bef (HTTP 500)";
    else out += ": HTTP " + std::to_string(resp.statusCode);
    return out;
}

static bool extractChatText(const std::string& body, std::string& content, std::string& err) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) { err = "response is not valid JSON"; return false; }
    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0) {
        cJSON* ch = cJSON_GetArrayItem(choices, 0);
        cJSON* msg = cJSON_GetObjectItem(ch, "message");
        if (msg) {
            cJSON* c = cJSON_GetObjectItem(msg, "content");
            if (cJSON_IsString(c) && c->valuestring) {
                content = c->valuestring;
            } else if (cJSON_IsArray(c)) {
                int cnt = cJSON_GetArraySize(c);
                for (int i = 0; i < cnt; ++i) {
                    cJSON* part = cJSON_GetArrayItem(c, i);
                    cJSON* t = cJSON_GetObjectItem(part, "text");
                    if (cJSON_IsString(t) && t->valuestring) content += t->valuestring;
                }
            }
        }
    }
    if (content.empty()) {
        cJSON* errobj = cJSON_GetObjectItem(root, "error");
        if (errobj) {
            cJSON* m = cJSON_GetObjectItem(errobj, "message");
            if (cJSON_IsString(m) && m->valuestring) err = m->valuestring;
            else err = "empty model reply";
        } else {
            err = "empty model reply";
        }
        cJSON_Delete(root);
        return false;
    }
    cJSON_Delete(root);
    return true;
}

static HttpResponse postVisionChat(std::vector<uint8_t> jpegData,
                                   const std::string& prompt,
                                   const std::string& apiKey,
                                   const std::string& baseUrl,
                                   const std::string& model,
                                   bool disableThinking) {
    HttpResponse bad;
    const size_t b64Len = ((jpegData.size() + 2) / 3) * 4;
    const std::string escPrompt = jsonEscape(prompt);
    const std::string escModel = jsonEscape(model);
    std::string body;
    body.reserve(512 + escPrompt.size() + escModel.size() + b64Len);
    body += "{\"model\":\"";
    body += escModel;
    body += "\"";
    if (disableThinking) body += ",\"thinking\":{\"type\":\"disabled\"}";
    body += ",\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"";
    body += escPrompt;
    body += "\"},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,";
    static const char* b64chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t n = jpegData.size();
    const uint8_t* p = jpegData.data();
    for (size_t i = 0; i < n; i += 3) {
        uint32_t val = ((uint32_t)p[i]) << 16;
        if (i + 1 < n) val |= ((uint32_t)p[i + 1]) << 8;
        if (i + 2 < n) val |= p[i + 2];
        body += b64chars[(val >> 18) & 0x3F];
        body += b64chars[(val >> 12) & 0x3F];
        body += (i + 1 < n) ? b64chars[(val >> 6) & 0x3F] : '=';
        body += (i + 2 < n) ? b64chars[val & 0x3F] : '=';
    }
    jpegData.clear();
    jpegData.shrink_to_fit();
    body += "\"}}]}]}";
    std::string url = baseUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";
    HttpResponse resp = HttpClient::post(url, body, {
        "Content-Type: application/json",
        "Authorization: Bearer " + apiKey
    }, 60L, 0);
    (void)bad;
    return resp;
}

static bool parseBoxItems(const std::string& content,
                          std::vector<FullscreenItem>& out,
                          std::string& err) {
    size_t b = content.find_first_of("{[");
    size_t e = content.find_last_of("}]");
    if (b == std::string::npos || e == std::string::npos || e <= b) {
        err = "model did not return JSON";
        return false;
    }
    std::string jsonPart = content.substr(b, e - b + 1);
    cJSON* jr = cJSON_Parse(jsonPart.c_str());
    if (!jr) { err = "invalid JSON in model reply"; return false; }
    cJSON* arr = nullptr;
    if (cJSON_IsArray(jr)) arr = jr;
    else {
        const char* keys[] = {"items", "blocks", "lines", "result", "translations"};
        for (const char* k : keys) {
            arr = cJSON_GetObjectItem(jr, k);
            if (cJSON_IsArray(arr)) break;
            arr = nullptr;
        }
    }
    if (!arr) { cJSON_Delete(jr); err = "JSON has no items/blocks array"; return false; }
    const int count = cJSON_GetArraySize(arr);
    constexpr int kMaxItems = 64;
    for (int i = 0; i < count && (int)out.size() < kMaxItems; ++i) {
        cJSON* o = cJSON_GetArrayItem(arr, i);
        if (!o || !cJSON_IsObject(o)) continue;
        std::string txt;
        const char* textKeys[] = {"text", "source", "src", "original", "translation", "translated", "target"};
        for (const char* k : textKeys) {
            cJSON* t = cJSON_GetObjectItem(o, k);
            if (cJSON_IsString(t) && t->valuestring) {
                txt = trimCopy(t->valuestring);
                if (!txt.empty()) break;
            }
        }
        if (txt.empty()) continue;
        txt = truncUtf8(txt, 300);
        float x = 0, y = 0, w = 0, h = 0;
        cJSON* jx = cJSON_GetObjectItem(o, "x");
        cJSON* jy = cJSON_GetObjectItem(o, "y");
        cJSON* jw = cJSON_GetObjectItem(o, "w");
        cJSON* jh = cJSON_GetObjectItem(o, "h");
        if (cJSON_IsNumber(jx) && cJSON_IsNumber(jy) && cJSON_IsNumber(jw) && cJSON_IsNumber(jh)) {
            x = (float)jx->valuedouble; y = (float)jy->valuedouble;
            w = (float)jw->valuedouble; h = (float)jh->valuedouble;
        } else {
            cJSON* bb = cJSON_GetObjectItem(o, "bbox");
            if (cJSON_IsArray(bb) && cJSON_GetArraySize(bb) >= 4) {
                cJSON* a0 = cJSON_GetArrayItem(bb, 0);
                cJSON* a1 = cJSON_GetArrayItem(bb, 1);
                cJSON* a2 = cJSON_GetArrayItem(bb, 2);
                cJSON* a3 = cJSON_GetArrayItem(bb, 3);
                if (cJSON_IsNumber(a0) && cJSON_IsNumber(a1) && cJSON_IsNumber(a2) && cJSON_IsNumber(a3)) {
                    float x0 = (float)a0->valuedouble, y0 = (float)a1->valuedouble;
                    float x1 = (float)a2->valuedouble, y1 = (float)a3->valuedouble;
                    x = x0; y = y0; w = x1 - x0; h = y1 - y0;
                } else continue;
            } else continue;
        }
        float maxv = std::max(std::max(std::fabs(x), std::fabs(y)), std::max(std::fabs(x + w), std::fabs(y + h)));
        if (maxv > 2.0f) {
            float scale = (maxv <= 100.0f) ? 100.0f : 1000.0f;
            x /= scale; y /= scale; w /= scale; h /= scale;
        }
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x > 1) x = 1;
        if (y > 1) y = 1;
        if (w > 1 - x) w = 1 - x;
        if (h > 1 - y) h = 1 - y;
        if (w < 0.004f || h < 0.006f) continue;
        FullscreenItem it;
        it.text = std::move(txt);
        it.x = x; it.y = y; it.w = w; it.h = h;
        out.push_back(std::move(it));
    }
    cJSON_Delete(jr);
    return true;
}

FullscreenOcrResult runOpenAiVisionOcr(std::vector<uint8_t> jpegData,
                                       const std::string& apiKey,
                                       const std::string& baseUrl,
                                       const std::string& model,
                                       const std::string& srcLang,
                                       bool disableThinking) {
    FullscreenOcrResult result;
    if (jpegData.empty()) { result.errorMsg = "OCR: empty screenshot"; return result; }
    if (apiKey.empty() || baseUrl.empty() || model.empty()) {
        result.errorMsg = "OCR: API Key / Base URL / Model missing";
        return result;
    }
    const std::string srcName = langName(srcLang, false);
    std::string prompt;
    prompt.reserve(1100);
    prompt += "You are an OCR and layout engine for game screenshots (1280x720). ";
    prompt += "Find every visible text block on the screen (dialogue, choices, menus, buttons, labels, signs) and return the ORIGINAL text exactly as shown. ";
    prompt += "The text is in ";
    prompt += srcName;
    prompt += ". Do NOT translate, do NOT summarize, do NOT add notes. ";
    prompt += "Return ONLY a JSON object, no markdown fences, in exactly this shape:\n";
    prompt += "{\"blocks\":[{\"text\":\"original text\",\"x\":0.123,\"y\":0.456,\"w\":0.500,\"h\":0.080}]}\n";
    prompt += "Field rules: \"x\",\"y\" are the left and top of the block's bounding box, \"w\",\"h\" its width and height, ";
    prompt += "normalized to 0..1 of the whole image (0,0 = top-left). Give the tight bounding box of each original text block, 3 decimals. ";
    prompt += "One block per separate text block; never merge separate dialogue lines or separate UI labels. ";
    prompt += "Keep line breaks inside a multi-line block. If there is no text, return {\"blocks\":[]}.";

    HttpResponse resp = postVisionChat(std::move(jpegData), prompt, apiKey, baseUrl, model, disableThinking);
    if (!resp.ok()) {
        result.errorMsg = httpErrorText(resp, "OCR");
        return result;
    }
    std::string content, err;
    if (!extractChatText(resp.body, content, err)) {
        result.errorMsg = "OCR: " + err;
        return result;
    }
    result.rawReply = truncUtf8(content, 240);
    std::vector<FullscreenItem> items;
    if (!parseBoxItems(content, items, err)) {
        result.errorMsg = "OCR: " + err;
        return result;
    }
    for (auto& it : items) {
        FullscreenBlock b;
        b.source = std::move(it.text);
        b.x = it.x; b.y = it.y; b.w = it.w; b.h = it.h;
        result.blocks.push_back(std::move(b));
    }
    result.success = true;
    return result;
}

FullscreenTextResult translateTexts(const std::vector<std::string>& lines,
                                    const std::string& apiKey,
                                    const std::string& baseUrl,
                                    const std::string& model,
                                    const std::string& srcLang,
                                    const std::string& dstLang,
                                    bool disableThinking) {
    FullscreenTextResult result;
    if (lines.empty()) { result.success = true; return result; }
    if (apiKey.empty() || baseUrl.empty() || model.empty()) {
        result.errorMsg = "Translate: API Key / Base URL / Model missing";
        return result;
    }
    const std::string srcName = langName(srcLang, false);
    const std::string dstName = langName(dstLang, true);
    std::string inputJson = "[";
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i) inputJson += ",";
        inputJson += "\"";
        inputJson += jsonEscape(lines[i]);
        inputJson += "\"";
    }
    inputJson += "]";

    std::string prompt;
    prompt.reserve(900 + inputJson.size());
    prompt += "You are a precise translation engine. Translate every string in this JSON array from ";
    prompt += srcName;
    prompt += " into ";
    prompt += dstName;
    prompt += ". Return ONLY a JSON object with no markdown fences and no explanation, in exactly this shape:\n";
    prompt += "{\"lines\":[\"translation 1\",\"translation 2\"]}\n";
    prompt += "Rules: exactly ";
    prompt += std::to_string(lines.size());
    prompt += " strings in \"lines\", same order as input; never merge, skip, reorder or add notes; keep each translation concise.\n";
    prompt += "Input: ";
    prompt += inputJson;

    const std::string escPrompt = jsonEscape(prompt);
    const std::string escModel = jsonEscape(model);
    std::string body;
    body.reserve(512 + escPrompt.size() + escModel.size());
    body += "{\"model\":\"";
    body += escModel;
    body += "\"";
    if (disableThinking) body += ",\"thinking\":{\"type\":\"disabled\"}";
    body += ",\"messages\":[{\"role\":\"user\",\"content\":\"";
    body += escPrompt;
    body += "\"}]}";

    std::string url = baseUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += "/chat/completions";
    HttpResponse resp = HttpClient::post(url, body, {
        "Content-Type: application/json",
        "Authorization: Bearer " + apiKey
    }, 60L, 0);
    body.clear();
    body.shrink_to_fit();
    if (!resp.ok()) {
        result.errorMsg = httpErrorText(resp, "Translate");
        return result;
    }
    std::string content, err;
    if (!extractChatText(resp.body, content, err)) {
        result.errorMsg = "Translate: " + err;
        return result;
    }
    size_t b = content.find_first_of("{[");
    size_t e = content.find_last_of("}]");
    bool parsed = false;
    if (b != std::string::npos && e != std::string::npos && e > b) {
        std::string jsonPart = content.substr(b, e - b + 1);
        cJSON* jr = cJSON_Parse(jsonPart.c_str());
        if (jr) {
            cJSON* arr = nullptr;
            if (cJSON_IsArray(jr)) arr = jr;
            else {
                const char* keys[] = {"lines", "translations", "items", "result", "texts"};
                for (const char* k : keys) {
                    arr = cJSON_GetObjectItem(jr, k);
                    if (cJSON_IsArray(arr)) break;
                    arr = nullptr;
                }
            }
            if (arr) {
                int cnt = cJSON_GetArraySize(arr);
                for (int i = 0; i < cnt; ++i) {
                    cJSON* it = cJSON_GetArrayItem(arr, i);
                    if (cJSON_IsString(it) && it->valuestring) {
                        result.translations.push_back(trimCopy(it->valuestring));
                    } else {
                        result.translations.emplace_back();
                    }
                }
                parsed = true;
            }
            cJSON_Delete(jr);
        }
    }
    if (!parsed || result.translations.size() != lines.size()) {
        result.translations.clear();
        result.errorMsg = "Translate: line count mismatch or invalid JSON";
        return result;
    }
    result.success = true;
    return result;
}

} // namespace Fullscreen
