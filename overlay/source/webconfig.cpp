#include "webconfig.hpp"
#include "config.hpp"
#include <cJSON.h>
#include <switch.h>
#include <qrcodegen.hpp>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#include <cctype>

namespace {

constexpr int kBasePort = 8898;
constexpr size_t kMaxRequestBytes = 96 * 1024;
constexpr int kMaxClients = 6;

int g_listenFd = -1;
bool g_sockInit = false;
bool g_started = false;
bool g_saved = false;
std::string g_token;
std::string g_url;
std::string g_error;
int g_qrN = 0;
std::vector<uint8_t> g_qr;

struct Client {
    int fd = -1;
    std::string inbuf;
    u64 tick = 0;
};
Client g_clients[kMaxClients];

void closeClient(int idx) {
    Client& c = g_clients[idx];
    if (c.fd >= 0) {
        close(c.fd);
        c.fd = -1;
    }
    c.inbuf.clear();
    c.tick = 0;
}

void closeAllClients() {
    for (int i = 0; i < kMaxClients; ++i) closeClient(i);
}

std::string toUpper(std::string s) {
    for (auto& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

std::string configToJson() {
    Config c = ConfigManager::load();
    cJSON* o = cJSON_CreateObject();
    const char* ocrStr = "ocrspace";
    if (c.ocrApi == OcrApi::GoogleVision) ocrStr = "vision";
    else if (c.ocrApi == OcrApi::OpenAiVision) ocrStr = "openai";
    else if (c.ocrApi == OcrApi::MoeTranslate) ocrStr = "moe";
    const char* transStr = "mymemory";
    if (c.translateApi == TranslateApi::DeepL) transStr = "deepl";
    else if (c.translateApi == TranslateApi::GoogleCloud) transStr = "googlecloud";
    else if (c.translateApi == TranslateApi::OpenAiTranslate) transStr = "openai";

    cJSON_AddStringToObject(o, "src_lang", c.srcLang.c_str());
    cJSON_AddStringToObject(o, "dst_lang", c.dstLang.c_str());
    cJSON_AddStringToObject(o, "ui_lang", c.uiLang.c_str());
    cJSON_AddStringToObject(o, "ocr_api", ocrStr);
    cJSON_AddStringToObject(o, "translate_api", transStr);
    cJSON_AddStringToObject(o, "moe_ocr_base_url", c.moeOcrBaseUrl.c_str());
    cJSON_AddStringToObject(o, "ocr_api_key", c.ocrApiKey.c_str());
    cJSON_AddStringToObject(o, "vision_api_key", c.visionApiKey.c_str());
    cJSON_AddStringToObject(o, "deepl_api_key", c.deeplApiKey.c_str());
    cJSON_AddStringToObject(o, "google_trans_api_key", c.googleTransApiKey.c_str());
    cJSON_AddStringToObject(o, "openai_vision_api_key", c.openaiVisionApiKey.c_str());
    cJSON_AddStringToObject(o, "openai_vision_base_url", c.openaiVisionBaseUrl.c_str());
    cJSON_AddStringToObject(o, "openai_model", c.openaiModel.c_str());
    cJSON_AddStringToObject(o, "openai_trans_api_key", c.openaiTransApiKey.c_str());
    cJSON_AddStringToObject(o, "openai_trans_base_url", c.openaiTransBaseUrl.c_str());
    cJSON_AddStringToObject(o, "openai_trans_model", c.openaiTransModel.c_str());
    cJSON_AddStringToObject(o, "fullscreen_api_key", c.fullscreenApiKey.c_str());
    cJSON_AddStringToObject(o, "fullscreen_base_url", c.fullscreenBaseUrl.c_str());
    cJSON_AddStringToObject(o, "fullscreen_model", c.fullscreenModel.c_str());
    cJSON_AddNumberToObject(o, "fullscreen_dim", c.fullscreenDim);
    cJSON_AddBoolToObject(o, "fullscreen_disable_thinking", c.fullscreenDisableThinking);
    cJSON_AddBoolToObject(o, "fullscreen_auto_refresh", c.fullscreenAutoRefresh);
    cJSON_AddBoolToObject(o, "fullscreen_ocr_mode", c.fullscreenOcrMode);
    cJSON_AddBoolToObject(o, "pretranslate_enabled", c.pretranslateEnabled);
    cJSON_AddStringToObject(o, "pretranslate_path", c.pretranslatePath.c_str());
    cJSON_AddNumberToObject(o, "pretranslate_threshold", c.pretranslateThreshold);
    cJSON_AddStringToObject(o, "fullscreen_api_source",
                            c.fullscreenApiSource == FullscreenApiSource::OpenAiVision ? "openai_vision" : "custom");
    cJSON_AddNumberToObject(o, "ocr_region_x", c.ocrRegion.x);
    cJSON_AddNumberToObject(o, "ocr_region_y", c.ocrRegion.y);
    cJSON_AddNumberToObject(o, "ocr_region_w", c.ocrRegion.w);
    cJSON_AddNumberToObject(o, "ocr_region_h", c.ocrRegion.h);
    cJSON_AddBoolToObject(o, "ocr_region_enabled", c.ocrRegion.enabled);
    cJSON_AddNumberToObject(o, "display_region_x", c.displayRegion.x);
    cJSON_AddNumberToObject(o, "display_region_y", c.displayRegion.y);
    cJSON_AddNumberToObject(o, "display_region_w", c.displayRegion.w);
    cJSON_AddNumberToObject(o, "display_region_h", c.displayRegion.h);
    cJSON_AddBoolToObject(o, "display_region_enabled", c.displayRegion.enabled);
    cJSON_AddNumberToObject(o, "hud_font_size", c.hudFontSize);
    cJSON_AddBoolToObject(o, "hud_bar_bg", c.hudBarBg);
    cJSON_AddBoolToObject(o, "hud_text_shadow", c.hudTextShadow);
    cJSON_AddNumberToObject(o, "hud_empty_grace_ms", c.hudEmptyGraceMs);
    cJSON_AddNumberToObject(o, "hud_exit_combo", (double)c.hudExitCombo);
    cJSON_AddNumberToObject(o, "hud_switch_combo", (double)c.hudSwitchCombo);
    cJSON_AddNumberToObject(o, "fullscreen_switch_combo", (double)c.fullscreenSwitchCombo);

    char* p = cJSON_PrintUnformatted(o);
    std::string out = p ? p : "{}";
    if (p) cJSON_free(p);
    cJSON_Delete(o);
    return out;
}

bool applyConfigJson(const std::string& body, std::string& err) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        err = "请求不是合法 JSON";
        return false;
    }
    Config c = ConfigManager::load();
    auto getStr = [&](const char* k, std::string& dst) {
        cJSON* v = cJSON_GetObjectItem(root, k);
        if (cJSON_IsString(v) && v->valuestring) dst = v->valuestring;
    };
    auto getBool = [&](const char* k, bool& dst) {
        cJSON* v = cJSON_GetObjectItem(root, k);
        if (cJSON_IsBool(v)) dst = cJSON_IsTrue(v) != 0;
    };
    auto getInt = [&](const char* k, int& dst) {
        cJSON* v = cJSON_GetObjectItem(root, k);
        if (cJSON_IsNumber(v)) dst = v->valueint;
    };

    std::string src, dst, ui;
    getStr("src_lang", src);
    getStr("dst_lang", dst);
    getStr("ui_lang", ui);
    if (!src.empty()) c.srcLang = toUpper(src);
    if (!dst.empty()) c.dstLang = toUpper(dst);
    if (!ui.empty()) c.uiLang = toUpper(ui);

    std::string s;
    s.clear(); getStr("ocr_api", s);
    if (s == "moe") c.ocrApi = OcrApi::MoeTranslate;
    else if (s == "openai") c.ocrApi = OcrApi::OpenAiVision;
    else if (s == "vision") c.ocrApi = OcrApi::GoogleVision;
    else if (s == "ocrspace") c.ocrApi = OcrApi::OcrSpace;

    s.clear(); getStr("translate_api", s);
    if (s == "deepl") c.translateApi = TranslateApi::DeepL;
    else if (s == "googlecloud") c.translateApi = TranslateApi::GoogleCloud;
    else if (s == "openai") c.translateApi = TranslateApi::OpenAiTranslate;
    else if (s == "mymemory") c.translateApi = TranslateApi::MyMemory;

    s.clear(); getStr("fullscreen_api_source", s);
    if (s == "openai_vision") c.fullscreenApiSource = FullscreenApiSource::OpenAiVision;
    else if (s == "custom") c.fullscreenApiSource = FullscreenApiSource::Custom;

    getStr("moe_ocr_base_url", c.moeOcrBaseUrl);
    getStr("ocr_api_key", c.ocrApiKey);
    getStr("vision_api_key", c.visionApiKey);
    getStr("deepl_api_key", c.deeplApiKey);
    getStr("google_trans_api_key", c.googleTransApiKey);
    getStr("openai_vision_api_key", c.openaiVisionApiKey);
    getStr("openai_vision_base_url", c.openaiVisionBaseUrl);
    getStr("openai_model", c.openaiModel);
    getStr("openai_trans_api_key", c.openaiTransApiKey);
    getStr("openai_trans_base_url", c.openaiTransBaseUrl);
    getStr("openai_trans_model", c.openaiTransModel);
    getStr("fullscreen_api_key", c.fullscreenApiKey);
    getStr("fullscreen_base_url", c.fullscreenBaseUrl);
    getStr("fullscreen_model", c.fullscreenModel);
    getInt("fullscreen_dim", c.fullscreenDim);
    if (c.fullscreenDim < 0) c.fullscreenDim = 0;
    if (c.fullscreenDim > 12) c.fullscreenDim = 12;
    getBool("fullscreen_disable_thinking", c.fullscreenDisableThinking);
    getBool("fullscreen_auto_refresh", c.fullscreenAutoRefresh);
    getBool("fullscreen_ocr_mode", c.fullscreenOcrMode);
    getBool("pretranslate_enabled", c.pretranslateEnabled);
    getStr("pretranslate_path", c.pretranslatePath);
    getInt("pretranslate_threshold", c.pretranslateThreshold);
    if (c.pretranslateThreshold < 0) c.pretranslateThreshold = 0;
    if (c.pretranslateThreshold > 100) c.pretranslateThreshold = 100;

    auto getNum = [&](const char* k, void* dst, bool isFloat) {
        cJSON* v = cJSON_GetObjectItem(root, k);
        if (!cJSON_IsNumber(v)) return;
        if (isFloat) *(float*)dst = (float)v->valuedouble;
        else *(int*)dst = v->valueint;
    };
    auto clamp01 = [](float& v) { if (v < 0.0f) v = 0.0f; if (v > 1.0f) v = 1.0f; };
    getNum("ocr_region_x", &c.ocrRegion.x, true);
    getNum("ocr_region_y", &c.ocrRegion.y, true);
    getNum("ocr_region_w", &c.ocrRegion.w, true);
    getNum("ocr_region_h", &c.ocrRegion.h, true);
    clamp01(c.ocrRegion.x); clamp01(c.ocrRegion.y); clamp01(c.ocrRegion.w); clamp01(c.ocrRegion.h);
    if (c.ocrRegion.w < 0.02f) c.ocrRegion.w = 0.02f;
    if (c.ocrRegion.h < 0.02f) c.ocrRegion.h = 0.02f;
    if (c.ocrRegion.x + c.ocrRegion.w > 1.0f) c.ocrRegion.w = 1.0f - c.ocrRegion.x;
    if (c.ocrRegion.y + c.ocrRegion.h > 1.0f) c.ocrRegion.h = 1.0f - c.ocrRegion.y;
    getBool("ocr_region_enabled", c.ocrRegion.enabled);

    getNum("display_region_x", &c.displayRegion.x, true);
    getNum("display_region_y", &c.displayRegion.y, true);
    getNum("display_region_w", &c.displayRegion.w, true);
    getNum("display_region_h", &c.displayRegion.h, true);
    clamp01(c.displayRegion.x); clamp01(c.displayRegion.y); clamp01(c.displayRegion.w); clamp01(c.displayRegion.h);
    if (c.displayRegion.w < 0.02f) c.displayRegion.w = 0.02f;
    if (c.displayRegion.h < 0.02f) c.displayRegion.h = 0.02f;
    if (c.displayRegion.x + c.displayRegion.w > 1.0f) c.displayRegion.w = 1.0f - c.displayRegion.x;
    if (c.displayRegion.y + c.displayRegion.h > 1.0f) c.displayRegion.h = 1.0f - c.displayRegion.y;
    getBool("display_region_enabled", c.displayRegion.enabled);

    getInt("hud_font_size", c.hudFontSize);
    if (c.hudFontSize < 14) c.hudFontSize = 14;
    if (c.hudFontSize > 44) c.hudFontSize = 44;
    getBool("hud_bar_bg", c.hudBarBg);
    getBool("hud_text_shadow", c.hudTextShadow);
    getInt("hud_empty_grace_ms", c.hudEmptyGraceMs);
    if (c.hudEmptyGraceMs < 0) c.hudEmptyGraceMs = 0;
    if (c.hudEmptyGraceMs > 60000) c.hudEmptyGraceMs = 60000;
    {
        cJSON* v = cJSON_GetObjectItem(root, "hud_exit_combo");
        if (cJSON_IsNumber(v) && v->valuedouble > 0) c.hudExitCombo = (u64)v->valuedouble & 0xFFFFULL;
    }
    {
        cJSON* v = cJSON_GetObjectItem(root, "hud_switch_combo");
        if (cJSON_IsNumber(v) && v->valuedouble > 0) c.hudSwitchCombo = (u64)v->valuedouble & 0xFFFFULL;
        v = cJSON_GetObjectItem(root, "fullscreen_switch_combo");
        if (cJSON_IsNumber(v) && v->valuedouble > 0) c.fullscreenSwitchCombo = (u64)v->valuedouble & 0xFFFFULL;
    }

    ConfigManager::save(c);
    cJSON_Delete(root);
    return true;
}

const char* kPageHtml = R"HTML(<!doctype html>
<html lang="zh"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>TranslateNX 配置</title>
<style>
body{margin:0;background:#111827;color:#e5e7eb;font:15px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif}
.wrap{max-width:680px;margin:0 auto;padding:16px 14px 40px}
h1{font-size:20px;margin:6px 0 4px}h2{font-size:15px;color:#93c5fd;margin:20px 0 8px;border-bottom:1px solid #374151;padding-bottom:5px}
p.hint{color:#9ca3af;font-size:13px;margin:4px 0 12px}
label{display:block;font-size:13px;color:#cbd5e1;margin:10px 0 4px}
input,select{width:100%;box-sizing:border-box;background:#1f2937;color:#f9fafb;border:1px solid #4b5563;border-radius:8px;padding:10px 11px;font-size:15px}
input[type=checkbox]{width:auto;margin-right:8px;transform:scale(1.15)}
.row{display:flex;gap:10px}.row>div{flex:1}
.check{display:flex;align-items:center;margin:10px 0;color:#e5e7eb}
button{border:0;border-radius:9px;padding:11px 16px;font-size:15px;font-weight:600}
.primary{background:#2563eb;color:#fff;width:100%;margin-top:16px}
.secondary{background:#374151;color:#e5e7eb}
.bar{display:flex;gap:10px;margin-top:10px}
#status{position:sticky;top:0;z-index:2;padding:9px 12px;border-radius:9px;margin:8px 0 4px;background:#1e3a8a;color:#dbeafe;font-size:14px}
#status.err{background:#7f1d1d;color:#fee2e2}#status.ok{background:#14532d;color:#dcfce7}
.secret{font-family:ui-monospace,monospace;font-size:13px}
.keys{display:flex;flex-wrap:wrap;gap:6px 16px;margin:6px 0 4px}.keys .check{margin:0;font-size:13px;min-width:54px}
</style></head><body><div class="wrap">
<h1>TranslateNX 配置</h1>
<p class="hint">修改后点底部「保存到 Switch」，会直接写入主机 config.ini。</p>
<div id="status">正在读取 Switch 配置…</div>

<h2>模型选择</h2>
<label>局部翻译模型</label>
<select id="local_model">
<option value="moe">MoeTranslate 手机（OCR+翻译）</option>
<option value="openai">OpenAI 视觉模型 + 翻译模型</option>
<option value="other">其他 OCR / 翻译 API</option>
</select>
<div class="row">
<div><label>OCR API</label><select id="ocr_api">
<option value="moe">MoeTranslate 手机</option><option value="openai">OpenAI Vision</option>
<option value="vision">Google Vision</option><option value="ocrspace">OCR.space</option></select></div>
<div><label>翻译 API</label><select id="translate_api">
<option value="openai">OpenAI Translate</option><option value="deepl">DeepL</option>
<option value="googlecloud">Google Cloud</option><option value="mymemory">MyMemory</option></select></div>
</div>
<label>全局翻译（全屏）模型</label>
<select id="fullscreen_api_source">
<option value="custom">其他接口（用全屏翻译 API 配置）</option>
<option value="openai_vision">OpenAI 视觉模型（用视觉模型 API 配置）</option>
</select>
<div class="row">
<div><label>全屏遮罩深浅 0-12</label><input id="fullscreen_dim" type="number" min="0" max="12" step="1"></div>
<div><label>界面语言</label><select id="ui_lang"><option value="ZH">中文</option><option value="EN">English</option><option value="TR">Türkçe</option></select></div>
</div>
<label class="check"><input id="fullscreen_auto_refresh" type="checkbox">全屏自动刷新（画面变化自动重译）</label>
<label class="check"><input id="fullscreen_disable_thinking" type="checkbox">关闭模型思考（WorkBuddy 本地接口提速）</label>
<label class="check"><input id="fullscreen_ocr_mode" type="checkbox">全屏翻译：OCR 分块 + 预翻译 + 文本翻译</label>
<label class="check"><input id="pretranslate_enabled" type="checkbox">启用内置预翻译（先查本地译文库）</label>
<label>预翻译译文库路径（文件或目录）</label><input id="pretranslate_path" placeholder="sdmc:/switch/TranslateNX/pretranslate">
<label>预翻译模糊匹配阈值 0-100（100=仅精确）</label><input id="pretranslate_threshold" type="number" min="0" max="100" step="1">

<h2>语言</h2>
<div class="row">
<div><label>源语言（如 JA / EN）</label><input id="src_lang" autocapitalize="characters"></div>
<div><label>目标语言（如 ZH / TR）</label><input id="dst_lang" autocapitalize="characters"></div>
</div>

<h2>API 配置</h2>
<label>MoeTranslate 手机地址</label>
<input id="moe_ocr_base_url" placeholder="http://192.168.1.4:8899">
<label>全屏翻译（其他接口）API Key</label><input id="fullscreen_api_key" class="secret" type="password" autocomplete="off">
<label>全屏翻译 Base URL</label><input id="fullscreen_base_url" placeholder="http://192.168.1.6:7863/v1">
<label>全屏翻译 Model</label><input id="fullscreen_model" placeholder="deepseek-v4.1-flash">
<label>视觉模型（OCR / OpenAI 视觉）API Key</label><input id="openai_vision_api_key" class="secret" type="password" autocomplete="off">
<label>视觉模型 Base URL</label><input id="openai_vision_base_url">
<label>视觉模型 Model</label><input id="openai_model">
<label>翻译模型（OpenAI Translate）API Key</label><input id="openai_trans_api_key" class="secret" type="password" autocomplete="off">
<label>翻译模型 Base URL</label><input id="openai_trans_base_url">
<label>翻译模型 Model</label><input id="openai_trans_model">
<label>OCR.space API Key</label><input id="ocr_api_key" class="secret" type="password" autocomplete="off">
<label>Google Vision API Key</label><input id="vision_api_key" class="secret" type="password" autocomplete="off">
<label>DeepL API Key</label><input id="deepl_api_key" class="secret" type="password" autocomplete="off">
<label>Google Cloud Translate API Key</label><input id="google_trans_api_key" class="secret" type="password" autocomplete="off">

<h2>HUD（自动翻译）</h2>
<div class="row">
<div><label>字体大小 14-44</label><input id="hud_font_size" type="number" min="14" max="44" step="1"></div>
<div><label>空译文保留（秒，0=不清空）</label><input id="hud_empty_grace_sec" type="number" min="0" max="60" step="1"></div>
</div>
<label class="check"><input id="hud_bar_bg" type="checkbox">显示黑色背景框</label>
<label class="check"><input id="hud_text_shadow" type="checkbox">文字阴影（关黑框时生效）</label>
<label>退出自动翻译组合键（至少选一个）</label>
<div class="keys">
<label class="check"><input class="comboKey" data-bit="2048" type="checkbox">-</label>
<label class="check"><input class="comboKey" data-bit="1024" type="checkbox">+</label>
<label class="check"><input class="comboKey" data-bit="256" type="checkbox">ZL</label>
<label class="check"><input class="comboKey" data-bit="512" type="checkbox">ZR</label>
<label class="check"><input class="comboKey" data-bit="64" type="checkbox">L</label>
<label class="check"><input class="comboKey" data-bit="128" type="checkbox">R</label>
<label class="check"><input class="comboKey" data-bit="1" type="checkbox">A</label>
<label class="check"><input class="comboKey" data-bit="2" type="checkbox">B</label>
<label class="check"><input class="comboKey" data-bit="4" type="checkbox">X</label>
<label class="check"><input class="comboKey" data-bit="8" type="checkbox">Y</label>
<label class="check"><input class="comboKey" data-bit="16" type="checkbox">L3</label>
<label class="check"><input class="comboKey" data-bit="32" type="checkbox">R3</label>
<label class="check"><input class="comboKey" data-bit="8192" type="checkbox">Up</label>
<label class="check"><input class="comboKey" data-bit="32768" type="checkbox">Down</label>
<label class="check"><input class="comboKey" data-bit="4096" type="checkbox">Left</label>
<label class="check"><input class="comboKey" data-bit="16384" type="checkbox">Right</label>
</div>
<label>自动翻译 → 全屏翻译 组合键（局部切全局）</label>
<div class="keys" id="keysHudSwitch"></div>
<label>全屏翻译 → 自动翻译 组合键（全局切局部）</label>
<div class="keys" id="keysFsSwitch"></div>

<h2>识别区域（局部 OCR，归一化 0-1）</h2>
<label class="check"><input id="ocr_region_enabled" type="checkbox">启用局部识别区域</label>
<div class="row">
<div><label>X（左）</label><input id="ocr_region_x" type="number" step="0.001" min="0" max="1"></div>
<div><label>Y（上）</label><input id="ocr_region_y" type="number" step="0.001" min="0" max="1"></div>
</div>
<div class="row">
<div><label>宽 W</label><input id="ocr_region_w" type="number" step="0.001" min="0" max="1"></div>
<div><label>高 H</label><input id="ocr_region_h" type="number" step="0.001" min="0" max="1"></div>
</div>

<h2>翻译显示区域（归一化 0-1）</h2>
<label class="check"><input id="display_region_enabled" type="checkbox">启用自定义显示区域</label>
<div class="row">
<div><label>X（左）</label><input id="display_region_x" type="number" step="0.001" min="0" max="1"></div>
<div><label>Y（上）</label><input id="display_region_y" type="number" step="0.001" min="0" max="1"></div>
</div>
<div class="row">
<div><label>宽 W</label><input id="display_region_w" type="number" step="0.001" min="0" max="1"></div>
<div><label>高 H</label><input id="display_region_h" type="number" step="0.001" min="0" max="1"></div>
</div>

<div class="bar"><button class="secondary" id="btnReload" type="button">重新读取</button>
<button class="secondary" id="btnSecrets" type="button">显示/隐藏密钥</button></div>
<button class="primary" id="btnSave" type="button">保存到 Switch</button>
</div>
<script>
const $=id=>document.getElementById(id);
const strIds=['src_lang','dst_lang','ui_lang','moe_ocr_base_url','openai_vision_base_url','openai_model','openai_trans_base_url','openai_trans_model','fullscreen_base_url','fullscreen_model','pretranslate_path'];
const secIds=['openai_vision_api_key','openai_trans_api_key','fullscreen_api_key','ocr_api_key','vision_api_key','deepl_api_key','google_trans_api_key'];
const numIds=['fullscreen_dim','hud_font_size','ocr_region_x','ocr_region_y','ocr_region_w','ocr_region_h','display_region_x','display_region_y','display_region_w','display_region_h','pretranslate_threshold'];
const boolIds=['fullscreen_auto_refresh','fullscreen_disable_thinking','fullscreen_ocr_mode','pretranslate_enabled','hud_bar_bg','hud_text_shadow','ocr_region_enabled','display_region_enabled'];
function status(t,cls){const e=$('status');e.textContent=t;e.className=cls||'';}
function syncPreset(){const o=$('ocr_api').value,t=$('translate_api').value;let p='other';if(o==='moe')p='moe';else if(o==='openai'&&t==='openai')p='openai';$('local_model').value=p;}
$('local_model').addEventListener('change',()=>{const v=$('local_model').value;if(v==='moe'){$('ocr_api').value='moe';}else if(v==='openai'){$('ocr_api').value='openai';$('translate_api').value='openai';}});
let secretsShown=false;
function toggleSecrets(){
  secretsShown=!secretsShown;
  document.querySelectorAll('.secret').forEach(e=>{e.type=secretsShown?'text':'password';});
  $('btnSecrets').textContent=secretsShown?'隐藏密钥':'显示密钥';
}
$('btnReload').addEventListener('click',()=>loadCfg(true));
$('btnSecrets').addEventListener('click',toggleSecrets);
$('btnSave').addEventListener('click',saveCfg);
function comboBoxes(){return document.querySelectorAll('.comboKey');}
function setCombo(mask){comboBoxes().forEach(e=>{const b=parseInt(e.dataset.bit,10);e.checked=!!(mask&b);});}
function getCombo(){let m=0;comboBoxes().forEach(e=>{if(e.checked)m|=parseInt(e.dataset.bit,10);});return m;}
const SW_KEYS=[[2048,'-'],[1024,'+'],[256,'ZL'],[512,'ZR'],[64,'L'],[128,'R'],[1,'A'],[2,'B'],[4,'X'],[8,'Y'],[16,'L3'],[32,'R3'],[8192,'Up'],[32768,'Down'],[4096,'Left'],[16384,'Right']];
function buildSwitchKeys(){[['keysHudSwitch','comboHudSwitch'],['keysFsSwitch','comboFsSwitch']].forEach(p=>{const box=$(p[0]);if(!box)return;SW_KEYS.forEach(kv=>{const l=document.createElement('label');l.className='check';const i=document.createElement('input');i.type='checkbox';i.className=p[1];i.dataset.bit=String(kv[0]);l.appendChild(i);l.appendChild(document.createTextNode(kv[1]));box.appendChild(l);});});}
function switchBoxes(cls){return document.querySelectorAll('.'+cls);}
function setSwitchCombo(cls,mask){switchBoxes(cls).forEach(e=>{e.checked=!!(mask&parseInt(e.dataset.bit,10));});}
function getSwitchCombo(cls){let m=0;switchBoxes(cls).forEach(e=>{if(e.checked)m|=parseInt(e.dataset.bit,10);});return m;}
buildSwitchKeys();
async function loadCfg(showMsg){
  try{
    const r=await fetch('api/config',{cache:'no-store'});
    if(!r.ok)throw new Error('HTTP '+r.status);
    const d=await r.json();
    for(const id of strIds.concat(secIds)){$(id).value=d[id]||'';}
    for(const id of numIds){$(id).value=d[id]??'';}
    $('hud_empty_grace_sec').value=Math.round((d.hud_empty_grace_ms||0)/1000);
    $('ocr_api').value=d.ocr_api||'ocrspace';
    $('translate_api').value=d.translate_api||'mymemory';
    $('fullscreen_api_source').value=d.fullscreen_api_source||'custom';
    for(const id of boolIds){$(id).checked=!!d[id];}
    setCombo(Number(d.hud_exit_combo||0));
    setSwitchCombo('comboHudSwitch',Number(d.hud_switch_combo||0));
    setSwitchCombo('comboFsSwitch',Number(d.fullscreen_switch_combo||0));
    syncPreset();
    if(showMsg)status('已读取 Switch 当前配置','ok');
  }catch(e){status('读取失败：'+e.message,'err');}
}
async function saveCfg(){
  try{
    const body={};
    for(const id of strIds.concat(secIds)){body[id]=$(id).value.trim();}
    const p=$('local_model').value;
    if(p==='moe'){body.ocr_api='moe';body.translate_api=$('translate_api').value;}
    else if(p==='openai'){body.ocr_api='openai';body.translate_api='openai';}
    else{body.ocr_api=$('ocr_api').value;body.translate_api=$('translate_api').value;}
    body.fullscreen_api_source=$('fullscreen_api_source').value;
    for(const id of numIds){body[id]=parseFloat($(id).value);}
    body.hud_empty_grace_ms=Math.round(parseFloat($('hud_empty_grace_sec').value||'0')*1000);
    for(const id of boolIds){body[id]=$(id).checked;}
    const mask=getCombo();
    if(!mask){status('退出组合键至少选择一个按键','err');return;}
    const maskHud=getSwitchCombo('comboHudSwitch');
    const maskFs=getSwitchCombo('comboFsSwitch');
    if(!maskHud||!maskFs){status('切换组合键至少选择一个按键','err');return;}
    body.hud_exit_combo=mask;
    body.hud_switch_combo=maskHud;
    body.fullscreen_switch_combo=maskFs;
    status('正在保存…');
    const r=await fetch('api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
    const d=await r.json();
    if(!d.ok)throw new Error(d.error||('HTTP '+r.status));
    await loadCfg(false);
    status('已保存到 Switch！按 B 退出，重新打开翻译即可生效。','ok');
  }catch(e){status('保存失败：'+e.message,'err');}
}
loadCfg(true);
</script></body></html>)HTML";

std::string makeResponse(int code, const char* status, const char* contentType, const std::string& body) {
    std::string r = "HTTP/1.1 " + std::to_string(code) + " " + status + "\r\n";
    r += "Content-Type: "; r += contentType; r += "\r\n";
    r += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    r += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    r += body;
    return r;
}

bool sendAll(int fd, const std::string& data) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(fd, data.data() + off, data.size() - off, 0);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return false;
    }
    return true;
}

std::string lowerCopy(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// 返回 true 表示本次请求已处理完（应关闭连接）；false 表示请求还不完整，继续等数据
bool tryHandleRequest(int fd, std::string& inbuf) {
    size_t hdrEnd = inbuf.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) {
        if (inbuf.size() > 32768) {
            sendAll(fd, makeResponse(400, "Bad Request", "text/plain", "bad request"));
            return true;
        }
        return false;
    }
    size_t headLen = hdrEnd + 4;
    size_t lineEnd = inbuf.find("\r\n");
    std::string reqLine = inbuf.substr(0, lineEnd == std::string::npos ? hdrEnd : lineEnd);
    size_t sp1 = reqLine.find(' ');
    size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
        sendAll(fd, makeResponse(400, "Bad Request", "text/plain", "bad request"));
        return true;
    }
    std::string method = reqLine.substr(0, sp1);
    std::string target = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qm = target.find('?');
    if (qm != std::string::npos) target.resize(qm);

    size_t contentLen = 0;
    {
        std::string headers = lowerCopy(inbuf.substr(0, headLen));
        size_t pos = headers.find("content-length:");
        if (pos != std::string::npos) {
            pos += 15;
            while (pos < headers.size() && (headers[pos] == ' ' || headers[pos] == '\t')) ++pos;
            contentLen = (size_t)strtoul(headers.c_str() + pos, nullptr, 10);
        }
    }
    if (contentLen > kMaxRequestBytes) {
        sendAll(fd, makeResponse(413, "Payload Too Large", "text/plain", "too large"));
        return true;
    }
    if (inbuf.size() < headLen + contentLen) return false; // 等 body
    std::string body = inbuf.substr(headLen, contentLen);

    std::string prefix = "/" + g_token;
    std::string resp;
    if (target == prefix + "/" || target == prefix) {
        resp = makeResponse(200, "OK", "text/html; charset=utf-8", kPageHtml);
    } else if (target == prefix + "/api/config") {
        if (method == "GET") {
            resp = makeResponse(200, "OK", "application/json; charset=utf-8", configToJson());
        } else if (method == "POST") {
            std::string err;
            if (applyConfigJson(body, err)) {
                g_saved = true;
                resp = makeResponse(200, "OK", "application/json; charset=utf-8", "{\"ok\":true}");
            } else {
                cJSON* e = cJSON_CreateObject();
                cJSON_AddBoolToObject(e, "ok", 0);
                cJSON_AddStringToObject(e, "error", err.c_str());
                char* p = cJSON_PrintUnformatted(e);
                resp = makeResponse(400, "Bad Request", "application/json; charset=utf-8", p ? p : "{\"ok\":false}");
                if (p) cJSON_free(p);
                cJSON_Delete(e);
            }
        } else {
            resp = makeResponse(405, "Method Not Allowed", "text/plain", "method not allowed");
        }
    } else {
        resp = makeResponse(404, "Not Found", "text/plain", "not found");
    }
    sendAll(fd, resp);
    return true;
}

} // namespace

namespace WebConfig {

bool start(std::string& outUrl) {
    stop();
    g_error.clear();

    u32 ip = 0;
    Result rc = nifmInitialize(NifmServiceType_User);
    if (R_SUCCEEDED(rc)) {
        nifmGetCurrentIpAddress(&ip);
        nifmExit();
    }
    if (ip == 0) {
        g_error = "Switch 未连接网络（请先连 Wi-Fi）";
        return false;
    }
    char ipStr[32];
    snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u",
             (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
             (unsigned)((ip >> 16) & 0xFF), (unsigned)((ip >> 24) & 0xFF));

    static const SocketInitConfig kSockCfg = {
        .tcp_tx_buf_size     = 0x8000,
        .tcp_rx_buf_size     = 0x4000,
        .tcp_tx_buf_max_size = 0x8000,
        .tcp_rx_buf_max_size = 0x8000,
        .udp_tx_buf_size     = 0x2400,
        .udp_rx_buf_size     = 0xA500,
        .sb_efficiency       = 1,
        .num_bsd_sessions    = 4,
        .bsd_service_type    = BsdServiceType_User,
    };
    rc = socketInitialize(&kSockCfg);
    if (R_FAILED(rc)) {
        g_error = "socketInitialize 失败";
        return false;
    }
    g_sockInit = true;

    int fd = -1;
    int port = 0;
    for (int p = kBasePort; p < kBasePort + 4; ++p) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) continue;
        int yes = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u16)p);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, (sockaddr*)&addr, sizeof(addr)) == 0 && listen(s, 4) == 0) {
            fd = s;
            port = p;
            break;
        }
        close(s);
    }
    if (fd < 0) {
        stop();
        g_error = "本地端口被占用或监听失败";
        return false;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    g_listenFd = fd;

    u64 seed = svcGetSystemTick() ^ (u64)(uintptr_t)&seed;
    seed ^= seed >> 33;
    seed *= 0xff51afd7ed558ccdULL;
    seed ^= seed >> 33;
    unsigned token = (unsigned)(seed % 900000ULL) + 100000U;
    char tok[16];
    snprintf(tok, sizeof(tok), "%06u", token);
    g_token = tok;
    g_url = std::string("http://") + ipStr + ":" + std::to_string(port) + "/" + g_token + "/";

    // URL 最大约 40 字节，MEDIUM 纠错下版本很小，不会触发 qrcodegen 的超长中止分支
    qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(g_url.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
    g_qrN = qr.getSize();
    g_qr.assign((size_t)g_qrN * (size_t)g_qrN, 0);
    for (int y = 0; y < g_qrN; ++y)
        for (int x = 0; x < g_qrN; ++x)
            g_qr[(size_t)y * (size_t)g_qrN + (size_t)x] = qr.getModule(x, y) ? 1 : 0;

    g_started = true;
    outUrl = g_url;
    return true;
}

void stop() {
    closeAllClients();
    if (g_listenFd >= 0) {
        close(g_listenFd);
        g_listenFd = -1;
    }
    if (g_sockInit) {
        socketExit();
        g_sockInit = false;
    }
    g_started = false;
    g_saved = false;
    g_qrN = 0;
    g_qr.clear();
}

void poll() {
    if (!g_started) return;
    const u64 now = svcGetSystemTick();

    // 处理所有活跃连接：浏览器会并发开多个连接（页面 / api/config / favicon 等）
    for (int i = 0; i < kMaxClients; ++i) {
        Client& cl = g_clients[i];
        if (cl.fd < 0) continue;
        char buf[2048];
        bool closed = false;
        for (;;) {
            ssize_t n = recv(cl.fd, buf, sizeof(buf), 0);
            if (n > 0) {
                cl.inbuf.append(buf, (size_t)n);
                if (cl.inbuf.size() > kMaxRequestBytes + 4096) {
                    sendAll(cl.fd, makeResponse(413, "Payload Too Large", "text/plain", "too large"));
                    closeClient(i);
                    closed = true;
                    break;
                }
            } else if (n == 0) {
                closeClient(i);
                closed = true;
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                closeClient(i);
                closed = true;
                break;
            }
        }
        if (closed) continue;
        if ((now - cl.tick) > 96000000ULL) { // 约 5 秒无进展
            closeClient(i);
            continue;
        }
        if (tryHandleRequest(cl.fd, cl.inbuf)) {
            closeClient(i);
        }
    }

    for (;;) {
        int c = accept(g_listenFd, nullptr, nullptr);
        if (c < 0) break;
        int slot = -1;
        for (int i = 0; i < kMaxClients; ++i) {
            if (g_clients[i].fd < 0) { slot = i; break; }
        }
        if (slot < 0) {
            close(c);
            continue;
        }
        int fl = fcntl(c, F_GETFL, 0);
        if (fl >= 0) fcntl(c, F_SETFL, fl | O_NONBLOCK);
        g_clients[slot].fd = c;
        g_clients[slot].tick = now;
        g_clients[slot].inbuf.clear();
    }
}

bool takeSaved() {
    if (!g_saved) return false;
    g_saved = false;
    return true;
}

const char* lastError() {
    return g_error.c_str();
}

int qrSize() { return g_qrN; }

bool qrModule(int x, int y) {
    if (x < 0 || y < 0 || x >= g_qrN || y >= g_qrN) return false;
    return g_qr[(size_t)y * (size_t)g_qrN + (size_t)x] != 0;
}

} // namespace WebConfig
