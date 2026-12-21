#pragma once
#include <string>
#include <vector>
#include <cstddef>
#include <cstdint>

// 在线预翻译库（沿用 MoeTranslate / flamecho 汉化站目录）：
//   https://www.flamecho.top/trans-games.json
// 每个条目提供「预翻译」zip 下载（多为 SQLite 译文库）。本模块负责：
//   - 拉取/缓存目录并用轻量解析提取预翻译条目（不用 cJSON 建整棵树，省内存）
//   - 流式下载 zip 到 SD、流式解压（zlib raw inflate）、把 SQLite 译文库转成
//     扁平 JSON（{"原文":"译文"}）存到预翻译库目录，供内置预翻译流式查库。
struct PreTranslateGameInfo {
    std::string name;
    std::string platform;
    std::string transDate;
    std::string url;
};

namespace PreTranslateOnline {
    // 目录 URL 与本地缓存
    extern const char* kCatalogUrl;
    extern const char* kCatalogCachePath;

    // 解析目录 JSON 文本，仅保留带「预翻译」下载链接的条目，按汉化时间倒序
    bool parseCatalogJson(const std::string& json, std::vector<PreTranslateGameInfo>& out, std::string& err);

    // 读取目录（24h 内缓存命中直接用；forceRefresh 或过期则联网，失败回退旧缓存）
    bool loadCatalog(std::vector<PreTranslateGameInfo>& out, std::string& err, bool forceRefresh = false);

    // 下载并安装一款游戏的预翻译库到 dir，输出生成的 JSON 路径
    bool downloadAndInstall(const PreTranslateGameInfo& game, const std::string& dir,
                            std::string& outPath, std::string& err);

    // SQLite 译文库 -> 扁平 JSON（流式按页读，内存几十 KB）
    bool convertSqliteToJson(const std::string& sqlitePath, const std::string& jsonPath,
                             size_t& outEntries, std::string& err);

    // zip 内条目提取（优先第一个 .json/.tsv；否则 .sqlite/.db 转 JSON）
    bool extractZipToJson(const std::string& zipPath, const std::string& dir,
                          const std::string& baseName, std::string& outPath, std::string& err);

    // 把游戏名清洗成安全的文件名主干（UTF-8，去非法字符，限长）
    std::string sanitizeFileName(const std::string& name);
}
