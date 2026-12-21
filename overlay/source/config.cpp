#include "config.hpp"
#include <switch.h>
#include <switch/applets/swkbd.h>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <vector>
#include <string>
#include <cctype>

static const char* CONFIG_PATH = "sdmc:/config/translate/config.ini";

// ─── Yardımcı: basit INI okuma ─────────────────────────────────────────────
static std::string iniGet(const char* path, const char* key) {
    FILE* f = fopen(path, "r");
    if (!f) return {};
    char line[512];
    std::string k(key);
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        std::string lkey(line, eq - line);
        // trim
        while (!lkey.empty() && (lkey.back() == ' ' || lkey.back() == '\t')) lkey.pop_back();
        if (lkey != k) continue;
        std::string val(eq + 1);
        while (!val.empty() && (val.back() == '\n' || val.back() == '\r' || val.back() == ' ')) val.pop_back();
        // trim 前导 = （防止 config.ini 手误写成 key==value）
        while (!val.empty() && val.front() == '=') val.erase(val.begin());
        fclose(f);
        return val;
    }
    fclose(f);
    return {};
}

namespace ConfigManager {

Config load() {
    FILE* f = fopen(CONFIG_PATH, "r");
    if (!f) {
        // Auto-create
        mkdir("sdmc:/config", 0777);
        mkdir("sdmc:/config/translate", 0777);
        f = fopen(CONFIG_PATH, "w");
        if (f) {
            fprintf(f, "ocr_api=vision\n");
            fprintf(f, "translate_api=deepl\n");
            fprintf(f, "src_lang=en\n");
            fprintf(f, "dst_lang=tr\n");
            fprintf(f, "ui_lang=en\n");
            fprintf(f, "ocr_api_key=\n");
            fprintf(f, "vision_api_key=\n");
            fprintf(f, "moe_ocr_base_url=\n");
            fprintf(f, "deepl_api_key=\n");
            fprintf(f, "google_trans_api_key=\n");
            fprintf(f, "fullscreen_api_key=\n");
            fprintf(f, "fullscreen_base_url=\n");
            fprintf(f, "fullscreen_model=\n");
            fprintf(f, "fullscreen_dim=6\n");
            fclose(f);
        }
    } else {
        fclose(f);
    }

    Config cfg;
    std::string ocrStr = iniGet(CONFIG_PATH, "ocr_api");
    if (ocrStr == "vision") cfg.ocrApi = OcrApi::GoogleVision;
    else if (ocrStr == "openai") cfg.ocrApi = OcrApi::OpenAiVision;
    else if (ocrStr == "moe") cfg.ocrApi = OcrApi::MoeTranslate;
    else cfg.ocrApi = OcrApi::OcrSpace;

    std::string transStr = iniGet(CONFIG_PATH, "translate_api");
    if (transStr == "deepl") cfg.translateApi = TranslateApi::DeepL;
    else if (transStr == "googlecloud") cfg.translateApi = TranslateApi::GoogleCloud;
    else if (transStr == "openai") cfg.translateApi = TranslateApi::OpenAiTranslate;
    else cfg.translateApi = TranslateApi::MyMemory;

    cfg.srcLang          = iniGet(CONFIG_PATH, "source_lang");
    if (cfg.srcLang.empty()) cfg.srcLang = iniGet(CONFIG_PATH, "src_lang"); // Fallback for old configs

    cfg.dstLang          = iniGet(CONFIG_PATH, "target_lang");
    if (cfg.dstLang.empty()) cfg.dstLang = iniGet(CONFIG_PATH, "dst_lang");

    cfg.uiLang           = iniGet(CONFIG_PATH, "ui_lang");
    
    cfg.ocrApiKey        = iniGet(CONFIG_PATH, "ocr_api_key");
    cfg.visionApiKey     = iniGet(CONFIG_PATH, "vision_api_key");
    cfg.moeOcrBaseUrl    = iniGet(CONFIG_PATH, "moe_ocr_base_url");
    cfg.openaiVisionApiKey  = iniGet(CONFIG_PATH, "openai_vision_api_key");
    cfg.openaiVisionBaseUrl = iniGet(CONFIG_PATH, "openai_vision_base_url");
    cfg.openaiModel         = iniGet(CONFIG_PATH, "openai_model");
    cfg.openaiTransApiKey   = iniGet(CONFIG_PATH, "openai_trans_api_key");
    cfg.openaiTransBaseUrl  = iniGet(CONFIG_PATH, "openai_trans_base_url");
    cfg.openaiTransModel    = iniGet(CONFIG_PATH, "openai_trans_model");

    // 全屏翻译（视觉模型）独立 API 字段先读原值，暂不回退
    cfg.fullscreenApiKey    = iniGet(CONFIG_PATH, "fullscreen_api_key");
    cfg.fullscreenBaseUrl   = iniGet(CONFIG_PATH, "fullscreen_base_url");
    cfg.fullscreenModel     = iniGet(CONFIG_PATH, "fullscreen_model");
    std::string fdim = iniGet(CONFIG_PATH, "fullscreen_dim");
    if (!fdim.empty()) cfg.fullscreenDim = atoi(fdim.c_str());
    if (cfg.fullscreenDim < 0) cfg.fullscreenDim = 0;
    if (cfg.fullscreenDim > 12) cfg.fullscreenDim = 12;
    std::string fthink = iniGet(CONFIG_PATH, "fullscreen_disable_thinking");
    if (!fthink.empty()) cfg.fullscreenDisableThinking = (atoi(fthink.c_str()) != 0);
    std::string fsrc = iniGet(CONFIG_PATH, "fullscreen_api_source");
    cfg.fullscreenApiSource = (fsrc == "openai_vision") ? FullscreenApiSource::OpenAiVision : FullscreenApiSource::Custom;
    std::string fautoref = iniGet(CONFIG_PATH, "fullscreen_auto_refresh");
    if (!fautoref.empty()) cfg.fullscreenAutoRefresh = (atoi(fautoref.c_str()) != 0);
    std::string focrm = iniGet(CONFIG_PATH, "fullscreen_ocr_mode");
    if (!focrm.empty()) cfg.fullscreenOcrMode = (atoi(focrm.c_str()) != 0);
    std::string pten = iniGet(CONFIG_PATH, "pretranslate_enabled");
    if (!pten.empty()) cfg.pretranslateEnabled = (atoi(pten.c_str()) != 0);
    std::string ptpath = iniGet(CONFIG_PATH, "pretranslate_path");
    if (!ptpath.empty()) cfg.pretranslatePath = ptpath;
    std::string ptthr = iniGet(CONFIG_PATH, "pretranslate_threshold");
    if (!ptthr.empty()) cfg.pretranslateThreshold = atoi(ptthr.c_str());
    if (cfg.pretranslateThreshold < 0) cfg.pretranslateThreshold = 0;
    if (cfg.pretranslateThreshold > 100) cfg.pretranslateThreshold = 100;

    // 兼容旧配置：旧的 openai_api_key / openai_base_url 作为视觉与翻译的共用 fallback
    std::string legacyKey = iniGet(CONFIG_PATH, "openai_api_key");
    std::string legacyUrl = iniGet(CONFIG_PATH, "openai_base_url");
    if (cfg.openaiVisionApiKey.empty())  cfg.openaiVisionApiKey  = legacyKey;
    if (cfg.openaiVisionBaseUrl.empty()) cfg.openaiVisionBaseUrl = legacyUrl;
    if (cfg.openaiTransApiKey.empty())   cfg.openaiTransApiKey   = legacyKey;
    if (cfg.openaiTransBaseUrl.empty())  cfg.openaiTransBaseUrl  = legacyUrl;

    // 全屏翻译未单独配置时，回退到视觉(OCR)模型的 key/base/model（旧 key 迁移之后再回退）
    if (cfg.fullscreenApiKey.empty())  cfg.fullscreenApiKey  = cfg.openaiVisionApiKey;
    if (cfg.fullscreenBaseUrl.empty()) cfg.fullscreenBaseUrl = cfg.openaiVisionBaseUrl;
    if (cfg.fullscreenModel.empty())   cfg.fullscreenModel   = cfg.openaiModel;
    
    cfg.deeplApiKey      = iniGet(CONFIG_PATH, "deepl_api_key");
    cfg.googleTransApiKey = iniGet(CONFIG_PATH, "google_trans_api_key");

    // OCR 识别区域（归一化 0..1，相对整图 1280x720）
    std::string rx = iniGet(CONFIG_PATH, "region_x");
    std::string ry = iniGet(CONFIG_PATH, "region_y");
    std::string rw = iniGet(CONFIG_PATH, "region_w");
    std::string rh = iniGet(CONFIG_PATH, "region_h");
    std::string ren = iniGet(CONFIG_PATH, "region_enabled");
    if (!rx.empty()) cfg.ocrRegion.x = (float)atof(rx.c_str());
    if (!ry.empty()) cfg.ocrRegion.y = (float)atof(ry.c_str());
    if (!rw.empty()) cfg.ocrRegion.w = (float)atof(rw.c_str());
    if (!rh.empty()) cfg.ocrRegion.h = (float)atof(rh.c_str());
    if (!ren.empty()) cfg.ocrRegion.enabled = (ren == "1" || ren == "true" || ren == "yes");

    // 翻译显示区域（归一化 0..1，相对 1280x720；默认关闭=顶部通栏）
    std::string dx = iniGet(CONFIG_PATH, "display_x");
    std::string dy = iniGet(CONFIG_PATH, "display_y");
    std::string dw = iniGet(CONFIG_PATH, "display_w");
    std::string dh = iniGet(CONFIG_PATH, "display_h");
    std::string den = iniGet(CONFIG_PATH, "display_enabled");
    if (!dx.empty()) cfg.displayRegion.x = (float)atof(dx.c_str());
    if (!dy.empty()) cfg.displayRegion.y = (float)atof(dy.c_str());
    if (!dw.empty()) cfg.displayRegion.w = (float)atof(dw.c_str());
    if (!dh.empty()) cfg.displayRegion.h = (float)atof(dh.c_str());
    if (!den.empty()) cfg.displayRegion.enabled = (den == "1" || den == "true" || den == "yes");

    // HUD 显示设置
    std::string hfs = iniGet(CONFIG_PATH, "hud_font_size");
    if (!hfs.empty()) cfg.hudFontSize = atoi(hfs.c_str());
    if (cfg.hudFontSize < 14) cfg.hudFontSize = 14;
    if (cfg.hudFontSize > 44) cfg.hudFontSize = 44;
    std::string hbg = iniGet(CONFIG_PATH, "hud_bar_bg");
    if (!hbg.empty()) cfg.hudBarBg = !(hbg == "0" || hbg == "false" || hbg == "no");
    std::string hts = iniGet(CONFIG_PATH, "hud_text_shadow");
    if (!hts.empty()) cfg.hudTextShadow = (hts == "1" || hts == "true" || hts == "yes");
    std::string heg = iniGet(CONFIG_PATH, "hud_empty_grace_ms");
    if (!heg.empty()) cfg.hudEmptyGraceMs = atoi(heg.c_str());
    if (cfg.hudEmptyGraceMs < 0) cfg.hudEmptyGraceMs = 0;
    if (cfg.hudEmptyGraceMs > 60000) cfg.hudEmptyGraceMs = 60000;
    std::string hec = iniGet(CONFIG_PATH, "hud_exit_combo");
    if (!hec.empty()) {
        unsigned long long v = strtoull(hec.c_str(), nullptr, 0);
        if (v != 0) cfg.hudExitCombo = (u64)v;
    }
    std::string hsw = iniGet(CONFIG_PATH, "hud_switch_combo");
    if (!hsw.empty()) {
        unsigned long long v = strtoull(hsw.c_str(), nullptr, 0);
        if (v != 0) cfg.hudSwitchCombo = (u64)v;
    }
    std::string fsw = iniGet(CONFIG_PATH, "fullscreen_switch_combo");
    if (!fsw.empty()) {
        unsigned long long v = strtoull(fsw.c_str(), nullptr, 0);
        if (v != 0) cfg.fullscreenSwitchCombo = (u64)v;
    }

    if (cfg.srcLang.empty()) cfg.srcLang = "en";
    if (cfg.dstLang.empty()) cfg.dstLang = "tr";
    if (cfg.uiLang.empty())  cfg.uiLang = "en";
    
    for (auto & c: cfg.srcLang) c = toupper((unsigned char)c);
    for (auto & c: cfg.dstLang) c = toupper((unsigned char)c);
    for (auto & c: cfg.uiLang) c = toupper((unsigned char)c);
    
    return cfg;
}

bool promptKeyboard(const char* title, std::string& out) {
    SwkbdConfig keyboard;
    if (R_FAILED(swkbdCreate(&keyboard, 0))) return false;
    swkbdConfigMakePresetDefault(&keyboard);
    swkbdConfigSetHeaderText(&keyboard, title);
    swkbdConfigSetInitialText(&keyboard, out.c_str());

    char buffer[512] = {};
    Result rc = swkbdShow(&keyboard, buffer, sizeof(buffer));
    swkbdClose(&keyboard);
    if (R_FAILED(rc)) return false;

    out = buffer;
    return true;
}

void save(const Config& cfg) {
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/translate", 0777);

    FILE* f = fopen(CONFIG_PATH, "r");
    std::vector<std::string> lines;
    bool foundOcrApi = false, foundTransApi = false, foundSrc = false, foundDst = false, foundUi = false;
    bool foundOaiKey = false, foundOaiUrl = false, foundOaiModel = false, foundOaiTransModel = false;
    bool foundOaiVisionKey = false, foundOaiVisionUrl = false, foundOaiTransKey = false, foundOaiTransUrl = false;
    bool foundDeeplKey = false, foundGoogleTransKey = false, foundOcrKey = false, foundVisionKey = false;
    bool foundMoeOcrUrl = false;

    const char* ocrStr = "ocrspace";
    if (cfg.ocrApi == OcrApi::GoogleVision) ocrStr = "vision";
    else if (cfg.ocrApi == OcrApi::OpenAiVision) ocrStr = "openai";
    else if (cfg.ocrApi == OcrApi::MoeTranslate) ocrStr = "moe";

    const char* transStr = "mymemory";
    if (cfg.translateApi == TranslateApi::DeepL) transStr = "deepl";
    else if (cfg.translateApi == TranslateApi::GoogleCloud) transStr = "googlecloud";
    else if (cfg.translateApi == TranslateApi::OpenAiTranslate) transStr = "openai";

    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            if (!s.empty() && s.back() != '\n') s += '\n';
            char* eq = strchr(line, '=');
            if (eq) {
                std::string lkey(line, eq - line);
                while (!lkey.empty() && (lkey.back() == ' ' || lkey.back() == '\t')) lkey.pop_back();
                
                std::string sl = cfg.srcLang; for(auto& c:sl) c=tolower((unsigned char)c);
                std::string dl = cfg.dstLang; for(auto& c:dl) c=tolower((unsigned char)c);
                std::string ul = cfg.uiLang;  for(auto& c:ul) c=tolower((unsigned char)c);
                
                if (lkey == "ocr_api") { lines.push_back("ocr_api=" + std::string(ocrStr) + "\n"); foundOcrApi = true; continue; }
                // 旧 key 迁移：openai_api_key → openai_vision_api_key + openai_trans_api_key（跳过旧行）
                if (lkey == "openai_api_key") {
                    if (!foundOaiVisionKey) { lines.push_back("openai_vision_api_key=" + cfg.openaiVisionApiKey + "\n"); foundOaiVisionKey = true; }
                    if (!foundOaiTransKey)   { lines.push_back("openai_trans_api_key=" + cfg.openaiTransApiKey + "\n"); foundOaiTransKey = true; }
                    foundOaiKey = true;
                    continue;
                }
                // 旧 key 迁移：openai_base_url → openai_vision_base_url + openai_trans_base_url（跳过旧行）
                if (lkey == "openai_base_url") {
                    if (!foundOaiVisionUrl) { lines.push_back("openai_vision_base_url=" + cfg.openaiVisionBaseUrl + "\n"); foundOaiVisionUrl = true; }
                    if (!foundOaiTransUrl)   { lines.push_back("openai_trans_base_url=" + cfg.openaiTransBaseUrl + "\n"); foundOaiTransUrl = true; }
                    foundOaiUrl = true;
                    continue;
                }
                if (lkey == "openai_vision_api_key") { lines.push_back("openai_vision_api_key=" + cfg.openaiVisionApiKey + "\n"); foundOaiVisionKey = true; continue; }
                if (lkey == "openai_vision_base_url") { lines.push_back("openai_vision_base_url=" + cfg.openaiVisionBaseUrl + "\n"); foundOaiVisionUrl = true; continue; }
                if (lkey == "openai_trans_api_key") { lines.push_back("openai_trans_api_key=" + cfg.openaiTransApiKey + "\n"); foundOaiTransKey = true; continue; }
                if (lkey == "openai_trans_base_url") { lines.push_back("openai_trans_base_url=" + cfg.openaiTransBaseUrl + "\n"); foundOaiTransUrl = true; continue; }
                if (lkey == "openai_model") { lines.push_back("openai_model=" + cfg.openaiModel + "\n"); foundOaiModel = true; continue; }
                if (lkey == "openai_trans_model") { lines.push_back("openai_trans_model=" + cfg.openaiTransModel + "\n"); foundOaiTransModel = true; continue; }
                if (lkey == "fullscreen_api_key" || lkey == "fullscreen_base_url" ||
                    lkey == "fullscreen_model" || lkey == "fullscreen_dim" ||
                    lkey == "fullscreen_disable_thinking" || lkey == "fullscreen_api_source" ||
                    lkey == "fullscreen_auto_refresh" || lkey == "fullscreen_ocr_mode" ||
                    lkey == "pretranslate_enabled" || lkey == "pretranslate_path" ||
                    lkey == "pretranslate_threshold") { continue; }
                if (lkey == "deepl_api_key") { lines.push_back("deepl_api_key=" + cfg.deeplApiKey + "\n"); foundDeeplKey = true; continue; }
                if (lkey == "google_trans_api_key") { lines.push_back("google_trans_api_key=" + cfg.googleTransApiKey + "\n"); foundGoogleTransKey = true; continue; }
                if (lkey == "ocr_api_key") { lines.push_back("ocr_api_key=" + cfg.ocrApiKey + "\n"); foundOcrKey = true; continue; }
                if (lkey == "vision_api_key") { lines.push_back("vision_api_key=" + cfg.visionApiKey + "\n"); foundVisionKey = true; continue; }
                if (lkey == "moe_ocr_base_url") { lines.push_back("moe_ocr_base_url=" + cfg.moeOcrBaseUrl + "\n"); foundMoeOcrUrl = true; continue; }
                if (lkey == "translate_api") { lines.push_back("translate_api=" + std::string(transStr) + "\n"); foundTransApi = true; continue; }
                if (lkey == "src_lang" || lkey == "source_lang") { lines.push_back("src_lang=" + sl + "\n"); foundSrc = true; continue; }
                if (lkey == "dst_lang" || lkey == "target_lang") { lines.push_back("dst_lang=" + dl + "\n"); foundDst = true; continue; }
                if (lkey == "ui_lang") { lines.push_back("ui_lang=" + ul + "\n"); foundUi = true; continue; }
                if (lkey == "region_x" || lkey == "region_y" || lkey == "region_w" ||
                    lkey == "region_h" || lkey == "region_enabled") { continue; }
                if (lkey == "display_x" || lkey == "display_y" || lkey == "display_w" ||
                    lkey == "display_h" || lkey == "display_enabled") { continue; }
                if (lkey == "hud_font_size" || lkey == "hud_bar_bg" || lkey == "hud_text_shadow" ||
                    lkey == "hud_empty_grace_ms" || lkey == "hud_exit_combo" ||
                    lkey == "hud_switch_combo" || lkey == "fullscreen_switch_combo") { continue; }
            }
            lines.push_back(s);
        }
        fclose(f);
    }
    
    std::string sl = cfg.srcLang; for(auto& c:sl) c=tolower((unsigned char)c);
    std::string dl = cfg.dstLang; for(auto& c:dl) c=tolower((unsigned char)c);
    std::string ul = cfg.uiLang;  for(auto& c:ul) c=tolower((unsigned char)c);

    if (!foundOcrApi) lines.push_back("ocr_api=" + std::string(ocrStr) + "\n");
    if (!foundTransApi) lines.push_back("translate_api=" + std::string(transStr) + "\n");
    if (!foundSrc) lines.push_back("src_lang=" + sl + "\n");
    if (!foundDst) lines.push_back("dst_lang=" + dl + "\n");
    if (!foundUi) lines.push_back("ui_lang=" + ul + "\n");
    if (!foundOaiModel) lines.push_back("openai_model=" + cfg.openaiModel + "\n");
    if (!foundOaiTransModel) lines.push_back("openai_trans_model=" + cfg.openaiTransModel + "\n");
    if (!foundOaiVisionKey) lines.push_back("openai_vision_api_key=" + cfg.openaiVisionApiKey + "\n");
    if (!foundOaiVisionUrl) lines.push_back("openai_vision_base_url=" + cfg.openaiVisionBaseUrl + "\n");
    if (!foundOaiTransKey) lines.push_back("openai_trans_api_key=" + cfg.openaiTransApiKey + "\n");
    if (!foundOaiTransUrl) lines.push_back("openai_trans_base_url=" + cfg.openaiTransBaseUrl + "\n");
    if (!foundDeeplKey) lines.push_back("deepl_api_key=" + cfg.deeplApiKey + "\n");
    if (!foundGoogleTransKey) lines.push_back("google_trans_api_key=" + cfg.googleTransApiKey + "\n");
    if (!foundOcrKey) lines.push_back("ocr_api_key=" + cfg.ocrApiKey + "\n");
    if (!foundVisionKey) lines.push_back("vision_api_key=" + cfg.visionApiKey + "\n");
    if (!foundMoeOcrUrl) lines.push_back("moe_ocr_base_url=" + cfg.moeOcrBaseUrl + "\n");
    // region_* 行在遍历阶段已被跳过（foundRegion），此处总是用当前值重写，确保修改能持久化
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "region_x=%.4f\n", cfg.ocrRegion.x);
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "region_y=%.4f\n", cfg.ocrRegion.y);
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "region_w=%.4f\n", cfg.ocrRegion.w);
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "region_h=%.4f\n", cfg.ocrRegion.h);
        lines.push_back(buf);
        lines.push_back(std::string("region_enabled=") + (cfg.ocrRegion.enabled ? "1" : "0") + "\n");
        snprintf(buf, sizeof(buf), "display_x=%.4f\n", cfg.displayRegion.x);
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "display_y=%.4f\n", cfg.displayRegion.y);
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "display_w=%.4f\n", cfg.displayRegion.w);
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "display_h=%.4f\n", cfg.displayRegion.h);
        lines.push_back(buf);
        lines.push_back(std::string("display_enabled=") + (cfg.displayRegion.enabled ? "1" : "0") + "\n");
        lines.push_back("hud_font_size=" + std::to_string(cfg.hudFontSize) + "\n");
        lines.push_back(std::string("hud_bar_bg=") + (cfg.hudBarBg ? "1" : "0") + "\n");
        lines.push_back(std::string("hud_text_shadow=") + (cfg.hudTextShadow ? "1" : "0") + "\n");
        lines.push_back("hud_empty_grace_ms=" + std::to_string(cfg.hudEmptyGraceMs) + "\n");
        lines.push_back("hud_exit_combo=" + std::to_string((unsigned long long)cfg.hudExitCombo) + "\n");
        lines.push_back("hud_switch_combo=" + std::to_string((unsigned long long)cfg.hudSwitchCombo) + "\n");
        lines.push_back("fullscreen_switch_combo=" + std::to_string((unsigned long long)cfg.fullscreenSwitchCombo) + "\n");
        // 全屏翻译 API：总是用当前内存值重写（允许设置页清空/修改后立即持久化）
        lines.push_back("fullscreen_api_key=" + cfg.fullscreenApiKey + "\n");
        lines.push_back("fullscreen_base_url=" + cfg.fullscreenBaseUrl + "\n");
        lines.push_back("fullscreen_model=" + cfg.fullscreenModel + "\n");
        lines.push_back("fullscreen_dim=" + std::to_string(cfg.fullscreenDim) + "\n");
        lines.push_back(std::string("fullscreen_disable_thinking=") + (cfg.fullscreenDisableThinking ? "1" : "0") + "\n");
        lines.push_back(std::string("fullscreen_api_source=") +
                        (cfg.fullscreenApiSource == FullscreenApiSource::OpenAiVision ? "openai_vision" : "custom") + "\n");
        lines.push_back(std::string("fullscreen_auto_refresh=") + (cfg.fullscreenAutoRefresh ? "1" : "0") + "\n");
        lines.push_back(std::string("fullscreen_ocr_mode=") + (cfg.fullscreenOcrMode ? "1" : "0") + "\n");
        lines.push_back(std::string("pretranslate_enabled=") + (cfg.pretranslateEnabled ? "1" : "0") + "\n");
        lines.push_back("pretranslate_path=" + cfg.pretranslatePath + "\n");
        lines.push_back("pretranslate_threshold=" + std::to_string(cfg.pretranslateThreshold) + "\n");
    }

    f = fopen(CONFIG_PATH, "w");
    if (f) {
        for (const auto& l : lines) {
            fprintf(f, "%s", l.c_str());
        }
        fclose(f);
    }
}

} // namespace ConfigManager
