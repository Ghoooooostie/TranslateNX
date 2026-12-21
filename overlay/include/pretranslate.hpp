#pragma once
#include <string>
#include <vector>

// 内置预翻译（本地译文库）：
//   把 MoeTranslate / LunaTranslator 风格的译文库文件（{"原文":"译文"} 的 JSON，
//   或 [{source,translation}] 记录数组，或 TSV「原文<TAB>译文」）放到 Switch SD 卡，
//   OCR 得到每块原文后先查库，命中直接用库里的译文，未命中再送翻译 API。
//
// 内存：库文件完全流式扫描（16KB 缓冲），不会把整份译文库读进内存；
//       只保留每个查询文本命中的最好结果 + 一个上限 512 条的小查询缓存，
//       额外常驻内存约几十 KB，不会撑爆 Switch 的 8MB 堆。
struct PreTranslateHit {
    std::string translation;   // 空 = 未命中
    float       score = 0.0f;  // 1.0 = 精确 / 规范化精确命中；<1 = 模糊相似度
    bool        exact = false;
};

namespace PreTranslate {
    // 为每个 query 查库。path 可以是单个文件或目录（目录下所有 .json/.tsv/.txt）。
    // thresholdPercent：模糊匹配最低相似度（0..100，100 = 只做精确/规范化精确）。
    std::vector<PreTranslateHit> lookup(const std::vector<std::string>& queries,
                                        const std::string& path,
                                        int thresholdPercent = 70);

    // 库文件/目录是否存在且可读
    bool available(const std::string& path);

    // 清空查询缓存（切换译文库或测试时调用；lookup 在 path/阈值变化时也会自动清）
    void clearCache();

    // 规范化（去掉标点/空白、全角转半角、取「」内主体），供单元测试使用
    std::string normalize(const std::string& text);
}
