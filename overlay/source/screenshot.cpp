#include "screenshot.hpp"
#include "render_sync.hpp"
#include <switch.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>

// 只保留 stb_image_write 用于 JPEG 编码；解码统一走 libjpeg（避免把整张 1280x720 解码成 RGB，
// 也避免把 stb_image 解码器链进 overlay 增大镜像体积/占用 8MB 堆）。
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <csetjmp>
#include <jpeglib.h>

// libjpeg 错误处理：默认 error_exit 会直接 exit()，这里改为 longjmp 回调用点
struct ScreenshotJpegErr {
    jpeg_error_mgr pub;
    jmp_buf        jb;
};
static void screenshotJpegErrorExit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<ScreenshotJpegErr*>(cinfo->err);
    longjmp(err->jb, 1);
}

// 解码整张 JPEG 为 RGB888（只用于已裁剪的小图，例如 900x180 ≈ 0.5MB）
static bool decodeJpegRgb(const std::vector<uint8_t>& data, int& outW, int& outH, std::vector<uint8_t>& out) {
    jpeg_decompress_struct cinfo;
    ScreenshotJpegErr jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = screenshotJpegErrorExit;
    if (setjmp(jerr.jb)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data.data(), (unsigned long)data.size());
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    outW = (int)cinfo.output_width;
    outH = (int)cinfo.output_height;
    const size_t stride = (size_t)outW * 3;
    out.resize(stride * (size_t)outH);
    for (int row = 0; row < outH; row++) {
        JSAMPROW rp = out.data() + stride * (size_t)row;
        jpeg_read_scanlines(&cinfo, &rp, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

// stb_image_write 原库没有提供内存版 JPEG 写入，这里用 to_func 封装一个。
struct JpgWriteMemContext {
    std::vector<uint8_t> buffer;
};

static void stbi_jpg_write_mem_func(void* context, void* data, int size) {
    auto* ctx = static_cast<JpgWriteMemContext*>(context);
    const auto* bytes = static_cast<const uint8_t*>(data);
    ctx->buffer.insert(ctx->buffer.end(), bytes, bytes + size);
}

static uint8_t* stbi_write_jpg_to_mem(const void* data, int w, int h, int comp, int quality, int* out_len) {
    JpgWriteMemContext ctx;
    if (!stbi_write_jpg_to_func(stbi_jpg_write_mem_func, &ctx, w, h, comp, data, quality)) {
        *out_len = 0;
        return nullptr;
    }
    *out_len = static_cast<int>(ctx.buffer.size());
    if (*out_len == 0) return nullptr;
    uint8_t* result = static_cast<uint8_t*>(STBIW_MALLOC(*out_len));
    if (!result) return nullptr;
    std::memcpy(result, ctx.buffer.data(), *out_len);
    return result;
}

namespace ScreenshotCapture {

Screenshot capture(int /*quality*/) {
    Screenshot result;

    // Ekran görüntüsü servisini başlat (Screen Capture Service)
    // 服务只打开一次并常驻，避免每轮 capsscInitialize/capsscExit 反复开/关会话造成分配抖动。
    static bool s_capsscReady = false;
    if (!s_capsscReady) {
        Result rcInit = capsscInitialize();
        if (R_FAILED(rcInit)) {
            return result;
        }
        s_capsscReady = true;
    }

    Result rc = 0;

    // 与主线程渲染互斥：拿同一把显示层锁，覆盖整个 capssc 调用（含 sysmodule 内部异步 VI 操作）；
    // 锁的生命周期通过把 capssc 调用包进内部作用域来保证——在返回前才释放。
    tnsync::DisplayLock displayLock;

    // JPEG buffer için 512 KB alan ayıralım (1.5 MB sysmodule heap'i için çok büyüktü, OOM/2168-0002 crashine yol açar)
    // 注意：512KB 只是 capssc 的临时接收缓冲，取到实际 JPEG 后立即释放，不长期占用 8MB overlay 堆。
    size_t bufSize = 512 * 1024;
    std::vector<unsigned char> capBuf(bufSize);

    u64 jpegSize = 0;
    // 5 saniye timeout. Önce sadece oyunu çekmeyi deneriz (ApplicationForDebug)
    rc = capsscCaptureJpegScreenShot(&jpegSize, capBuf.data(), bufSize, ViLayerStack_ApplicationForDebug, 5000000000ULL);
    
    // Eğer sadece oyunu çekmek başarısız olursa veya boş dönerse, Default (Tüm katmanlar) ile tekrar deneriz
    if (R_FAILED(rc) || jpegSize == 0) {
        jpegSize = 0;
        rc = capsscCaptureJpegScreenShot(&jpegSize, capBuf.data(), bufSize, ViLayerStack_Default, 5000000000ULL);
    }
    
    if (R_FAILED(rc) || jpegSize == 0) {
        result.jpegData.clear();
        return result;
    }

    result.jpegData.assign(capBuf.data(), capBuf.data() + jpegSize);
    result.width  = 1280;
    result.height = 720;

    return result;
}

} // namespace ScreenshotCapture

// Screenshot 是全局命名空间的结构体，其成员实现也必须在全局命名空间
bool Screenshot::regionCrop(float rx, float ry, float rw, float rh) {
    if (jpegData.empty()) return false;

    // 用 libjpeg 逐行解码，只保留裁剪区域像素（stb 需要整张 1280x720 RGB ≈ 2.76MB，
    // 在 8MB overlay 堆里会 OOM；这里只占裁剪区域 ≈ 0.5MB + 一行 3.8KB 临时缓冲）。
    jpeg_decompress_struct cinfo;
    ScreenshotJpegErr jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = screenshotJpegErrorExit;
    if (setjmp(jerr.jb)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, jpegData.data(), (unsigned long)jpegData.size());
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    const int fullW = (int)cinfo.output_width;
    const int fullH = (int)cinfo.output_height;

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
        jpeg_finish_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    std::vector<uint8_t> sub((size_t)w * h * 3);
    std::vector<uint8_t> rowBuf((size_t)fullW * 3);
    const size_t rowOutBytes = (size_t)w * 3;
    for (int row = 0; row < fullH; row++) {
        JSAMPROW rp = rowBuf.data();
        jpeg_read_scanlines(&cinfo, &rp, 1);
        if (row >= y && row < y + h) {
            std::memcpy(sub.data() + (size_t)(row - y) * rowOutBytes,
                        rowBuf.data() + (size_t)x * 3, rowOutBytes);
        }
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    // 重新编码为 JPEG（质量 70）
    int len = 0;
    uint8_t* jpg = stbi_write_jpg_to_mem(sub.data(), w, h, 3, 70, &len);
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

    int imgW = 0, imgH = 0;
    std::vector<uint8_t> imgBuf;
    if (!decodeJpegRgb(jpegData, imgW, imgH, imgBuf)) return false;
    uint8_t* img = imgBuf.data();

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
        return false;
    }

    // 涂黑交集区域
    const size_t rowBytes = (size_t)(lx1 - lx0) * 3;
    for (int row = ly0; row < ly1; row++) {
        std::memset(img + ((size_t)row * imgW + lx0) * 3, 0, rowBytes);
    }

    int len = 0;
    uint8_t* jpg = stbi_write_jpg_to_mem(img, imgW, imgH, 3, 70, &len);
    if (!jpg) return false;
    jpegData.assign(jpg, jpg + len);
    STBIW_FREE(jpg);
    return true;
}

