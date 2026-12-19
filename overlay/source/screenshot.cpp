#include "screenshot.hpp"
#include <switch.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>

// stb 图像解码/编码实现（仅在本文件实例化一次）
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// stb_image_write 原库没有提供内存版 JPEG 写入，这里用 to_func 封装一个。
struct JpgWriteMemContext {
    std::vector<stbi_uc> buffer;
};

static void stbi_jpg_write_mem_func(void* context, void* data, int size) {
    auto* ctx = static_cast<JpgWriteMemContext*>(context);
    const auto* bytes = static_cast<const stbi_uc*>(data);
    ctx->buffer.insert(ctx->buffer.end(), bytes, bytes + size);
}

static stbi_uc* stbi_write_jpg_to_mem(const void* data, int w, int h, int comp, int quality, int* out_len) {
    JpgWriteMemContext ctx;
    if (!stbi_write_jpg_to_func(stbi_jpg_write_mem_func, &ctx, w, h, comp, data, quality)) {
        *out_len = 0;
        return nullptr;
    }
    *out_len = static_cast<int>(ctx.buffer.size());
    if (*out_len == 0) return nullptr;
    stbi_uc* result = static_cast<stbi_uc*>(STBIW_MALLOC(*out_len));
    if (!result) return nullptr;
    std::memcpy(result, ctx.buffer.data(), *out_len);
    return result;
}

namespace ScreenshotCapture {

Screenshot capture(int /*quality*/) {
    Screenshot result;

    // Ekran görüntüsü servisini başlat (Screen Capture Service)
    Result rc = capsscInitialize();
    if (R_FAILED(rc)) {
        return result;
    }

    // JPEG buffer için 512 KB alan ayıralım (1.5 MB sysmodule heap'i için çok büyüktü, OOM/2168-0002 crashine yol açar)
    size_t bufSize = 512 * 1024;
    result.jpegData.resize(bufSize);

    u64 jpegSize = 0;
    // 5 saniye timeout. Önce sadece oyunu çekmeyi deneriz (ApplicationForDebug)
    rc = capsscCaptureJpegScreenShot(&jpegSize, result.jpegData.data(), bufSize, ViLayerStack_ApplicationForDebug, 5000000000ULL);
    
    // Eğer sadece oyunu çekmek başarısız olursa veya boş dönerse, Default (Tüm katmanlar) ile tekrar deneriz
    if (R_FAILED(rc) || jpegSize == 0) {
        jpegSize = 0;
        rc = capsscCaptureJpegScreenShot(&jpegSize, result.jpegData.data(), bufSize, ViLayerStack_Default, 5000000000ULL);
    }
    
    if (R_FAILED(rc) || jpegSize == 0) {
        result.jpegData.clear();
        capsscExit();
        return result;
    }

    result.jpegData.resize(jpegSize);
    result.width  = 1280;
    result.height = 720;

    capsscExit();
    return result;
}

} // namespace ScreenshotCapture

// Screenshot 是全局命名空间的结构体，其成员实现也必须在全局命名空间
bool Screenshot::regionCrop(float rx, float ry, float rw, float rh) {
    if (jpegData.empty()) return false;

    // 解码整张 JPEG → RGB
    int fullW = 0, fullH = 0, channels = 0;
    stbi_uc* full = stbi_load_from_memory(jpegData.data(), (int)jpegData.size(), &fullW, &fullH, &channels, 3);
    if (!full) return false;

    // 归一化区域 → 整图像素矩形
    int x = (int)(rx * fullW);
    int y = (int)(ry * fullH);
    int w = (int)(rw * fullW);
    int h = (int)(rh * fullH);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > fullW) w = fullW - x;
    if (y + h > fullH) h = fullH - y;
    if (w < 1) w = 1;
    if (h < 1) h = 1;

    // 区域覆盖整图 → 不裁剪
    if (x == 0 && y == 0 && w == fullW && h == fullH) {
        regionX = 0; regionY = 0; regionW = fullW; regionH = fullH;
        stbi_image_free(full);
        return false;
    }

    // 拷贝区域像素
    std::vector<stbi_uc> sub((size_t)w * h * 3);
    for (int row = 0; row < h; row++) {
        const stbi_uc* src = full + ((size_t)(y + row) * fullW + x) * 3;
        stbi_uc* dst = sub.data() + (size_t)row * w * 3;
        std::memcpy(dst, src, (size_t)w * 3);
    }
    stbi_image_free(full);

    // 重新编码为 JPEG（质量 70）
    int len = 0;
    stbi_uc* jpg = stbi_write_jpg_to_mem(sub.data(), w, h, 3, 70, &len);
    if (!jpg) { return false; }

    jpegData.assign(jpg, jpg + len);
    STBIW_FREE(jpg);

    width  = w;
    height = h;
    regionX = x; regionY = y; regionW = w; regionH = h;
    return true;
}

bool Screenshot::maskNormalizedRect(float nx, float ny, float nw, float nh) {
    if (jpegData.empty()) return false;

    // 当前裁剪图对应的整图矩形（默认整图 1280x720）
    int baseX = regionX, baseY = regionY;
    int baseW = (regionW > 0) ? regionW : 1280;
    int baseH = (regionH > 0) ? regionH : 720;

    // 整图归一化矩形 → 裁剪图局部像素矩形
    int lx0 = (int)(nx * 1280.0f) - baseX;
    int ly0 = (int)(ny * 720.0f) - baseY;
    int lx1 = (int)((nx + nw) * 1280.0f) - baseX;
    int ly1 = (int)((ny + nh) * 720.0f) - baseY;

    // 未与当前裁剪区相交 → 直接返回，省掉解码/重编码（只比较整图坐标）
    if (lx1 <= 0 || ly1 <= 0 || lx0 >= baseW || ly0 >= baseH) return false;

    int imgW = 0, imgH = 0, channels = 0;
    stbi_uc* img = stbi_load_from_memory(jpegData.data(), (int)jpegData.size(), &imgW, &imgH, &channels, 3);
    if (!img) return false;

    // 裁剪图像素 ↔ 整图像素（正常情况下 1:1，这里按比例兼容）
    if (baseW != imgW || baseH != imgH) {
        const double sx = (double)imgW / (double)baseW;
        const double sy = (double)imgH / (double)baseH;
        lx0 = (int)(lx0 * sx); lx1 = (int)(lx1 * sx);
        ly0 = (int)(ly0 * sy); ly1 = (int)(ly1 * sy);
    }
    lx0 = std::max(0, lx0); ly0 = std::max(0, ly0);
    lx1 = std::min(imgW, lx1); ly1 = std::min(imgH, ly1);
    if (lx0 >= lx1 || ly0 >= ly1) {
        stbi_image_free(img);
        return false;
    }

    // 涂黑交集区域
    const size_t rowBytes = (size_t)(lx1 - lx0) * 3;
    for (int row = ly0; row < ly1; row++) {
        std::memset(img + ((size_t)row * imgW + lx0) * 3, 0, rowBytes);
    }

    int len = 0;
    stbi_uc* jpg = stbi_write_jpg_to_mem(img, imgW, imgH, 3, 70, &len);
    stbi_image_free(img);
    if (!jpg) return false;
    jpegData.assign(jpg, jpg + len);
    STBIW_FREE(jpg);
    return true;
}

