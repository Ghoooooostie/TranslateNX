#include "screenshot.hpp"
#include "render_sync.hpp"
#include <switch.h>
#include <algorithm>
#include <csetjmp>
#include <cstdlib>
#include <cstring>
#include <jpeglib.h>

// 本工程用 -fno-exceptions 编译：std::vector / operator new 分配失败会走
// std::__throw_bad_alloc → std::terminate → abort → _exit，整机崩溃(2168-0001)。
// 8MB overlay 堆里 UI(framebuffer 3.7MB) + 字体 + worker 线程栈之后，只剩不到 1MB 可用，
// 而且 malloc 拿不到大块连续内存。所以这里的原则：
//   1) 不再做“整张裁剪图 RGB 缓冲”(~490KB) 这种大分配：裁剪/涂黑全部按行流式解码→编码；
//   2) 唯一的大块是 capssc 截屏接收缓冲 512KB，截完立刻 realloc 缩到实际 JPEG 大小；
//   3) 所有 malloc 都判空，失败只置 oom/failReason，跳过本轮，绝不抛异常。
static uint8_t* allocPixels(size_t n) {
    if (n == 0) n = 1;
    return static_cast<uint8_t*>(std::malloc(n));
}

// 探测能否真的拿到 n 字节，用于 std::vector::assign 这类还会抛异常的调用之前。
static bool heapCanAlloc(size_t n) {
    void* p = std::malloc(n ? n : 1);
    if (!p) return false;
    std::free(p);
    return true;
}

// libjpeg 错误处理：默认 error_exit 会直接 exit()，这里改为 longjmp 回调用点。
struct JpegErrMgr {
    jpeg_error_mgr pub;
    jmp_buf        jb;
};
static void screenshotJpegErrorExit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegErrMgr*>(cinfo->err);
    longjmp(err->jb, 1);
}

namespace ScreenshotCapture {

// capssc 截屏接收缓冲：只在这一步短暂占用。
static const size_t kCaptureBufSize = 512 * 1024;

namespace {
// caps:sc 会话每轮截屏成对打开/关闭（RAII）：以前常驻不调用 capsscExit，会话数会累计，
// 用够次数后 capsscInitialize 直接返回 0x615 并持续失败 → “OCR 错误：无法截取屏幕”。
struct CapsscGuard {
    bool opened = false;
    Result init() {
        Result rc = capsscInitialize();
        if (R_SUCCEEDED(rc)) opened = true;
        return rc;
    }
    ~CapsscGuard() { if (opened) capsscExit(); }
};
} // namespace

Screenshot capture(int /*quality*/, bool displayLockHeld) {
    Screenshot result;

    CapsscGuard capssc;
    Result rcInit = capssc.init();
    if (R_FAILED(rcInit)) {
        result.failReason = "capsscInitialize";
        result.failRc = (uint32_t)rcInit;
        return result;
    }

    // 与主线程渲染互斥：拿同一把显示层锁，覆盖整个 capssc 调用。
    // 从 libtesla 主循环的 Gui::update() 里调用时，外层已经持有这把非递归 mutex，
    // 再锁一次会死锁（表现为进全屏模式后卡住、一点反应都没有），此时传 displayLockHeld=true 跳过。
    std::unique_lock<std::mutex> displayLock(tnsync::g_displayMutex, std::defer_lock);
    if (!displayLockHeld) displayLock.lock();

    uint8_t* capBuf = allocPixels(kCaptureBufSize);
    if (!capBuf) {
        result.failReason = "capbuf malloc";
        result.failSize = kCaptureBufSize;
        return result;
    }

    u64 jpegSize = 0;
    Result rc = capsscCaptureJpegScreenShot(&jpegSize, capBuf, kCaptureBufSize,
                                            ViLayerStack_ApplicationForDebug, 5000000000ULL);
    // 只截游戏层失败/为空时，退回 Default（全部图层）再试一次
    if (R_FAILED(rc) || jpegSize == 0) {
        jpegSize = 0;
        rc = capsscCaptureJpegScreenShot(&jpegSize, capBuf, kCaptureBufSize,
                                         ViLayerStack_Default, 5000000000ULL);
    }
    if (R_FAILED(rc) || jpegSize == 0 || jpegSize > kCaptureBufSize) {
        result.failReason = "capssc";
        result.failRc = (uint32_t)rc;
        result.failSize = (size_t)jpegSize;
        std::free(capBuf);
        return result;
    }

    // 就地缩到实际 JPEG 大小（不复制、不额外申请第二块内存）；realloc 失败就保留原缓冲。
    uint8_t* shrunk = static_cast<uint8_t*>(std::realloc(capBuf, (size_t)jpegSize));
    result.setFull(shrunk ? shrunk : capBuf, (size_t)jpegSize);
    result.width  = 1280;
    result.height = 720;
    return result;
}

} // namespace ScreenshotCapture

// 把整图原始 JPEG 搬进 jpegData（仅未裁剪路径 / 裁剪区域=整图时用）。
void Screenshot::materialize() {
    if (jpegData.empty() && fullBuf_ && fullLen_ > 0) {
        if (!heapCanAlloc(fullLen_)) {
            oom = true;
            releaseFull();
            return;
        }
        jpegData.assign(fullBuf_, fullBuf_ + fullLen_);
    }
    releaseFull();
}

// 逐行解码整图 JPEG，只把裁剪区域的行送进 libjpeg 编码器重新压缩。
// 不分配 w*h*3 的中间像素缓冲（原来 922x178x3 ≈ 490KB，堆里拿不到这么大的连续块）。
bool Screenshot::regionCrop(float rx, float ry, float rw, float rh) {
    if (!fullBuf_ || fullLen_ == 0) return false;

    jpeg_decompress_struct dinfo;
    jpeg_compress_struct   cinfo;
    JpegErrMgr em;
    uint8_t* volatile rowBuf = nullptr;
    unsigned char* volatile outBuf = nullptr;
    unsigned long volatile outLen = 0;
    volatile bool dInit = false, cInit = false;

    // longjmp 会跳过 C++ 析构：这里所有待释放的东西都是裸指针/POD，且在 longjmp 前已写入内存（volatile）
    if (setjmp(em.jb)) {
        if (cInit) jpeg_destroy_compress(&cinfo);
        if (dInit) jpeg_destroy_decompress(&dinfo);
        std::free(rowBuf);
        std::free(outBuf);
        oom = true;
        releaseFull();
        return false;
    }

    // ── 解码器：逐行读源 JPEG ──────────────────────────────────────────
    dinfo.err = jpeg_std_error(&em.pub);
    em.pub.error_exit = screenshotJpegErrorExit;
    jpeg_create_decompress(&dinfo);
    dInit = true;
    jpeg_mem_src(&dinfo, fullBuf_, (unsigned long)fullLen_);
    jpeg_read_header(&dinfo, TRUE);
    dinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&dinfo);

    const int fullW = (int)dinfo.output_width;
    const int fullH = (int)dinfo.output_height;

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

    // 区域覆盖整图 → 不裁剪，直接把整图搬进 jpegData（与原语义一致：返回 false）
    if (x == 0 && y == 0 && w == fullW && h == fullH) {
        jpeg_abort_decompress(&dinfo);
        jpeg_destroy_decompress(&dinfo);
        dInit = false;
        materialize();
        return false;
    }

    rowBuf = allocPixels((size_t)fullW * 3);
    if (!rowBuf) {
        jpeg_destroy_decompress(&dinfo);
        std::free(rowBuf);
        oom = true;
        releaseFull();
        return false;
    }

    // ── 编码器：直接把裁剪行写进内存 JPEG ────────────────────────────
    cinfo.err = jpeg_std_error(&em.pub);
    em.pub.error_exit = screenshotJpegErrorExit;
    jpeg_create_compress(&cinfo);
    cInit = true;
    jpeg_mem_dest(&cinfo, (unsigned char**)&outBuf, (unsigned long*)&outLen);
    cinfo.image_width  = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 70, TRUE);
    cinfo.dct_method = JDCT_IFAST;
    jpeg_start_compress(&cinfo, TRUE);

    const size_t cropRowBytes = (size_t)w * 3;
    for (int row = 0; row < fullH; row++) {
        JSAMPROW rp = rowBuf;
        jpeg_read_scanlines(&dinfo, &rp, 1);
        if (row >= y && row < y + h) {
            if (x > 0) std::memmove(rowBuf, rowBuf + (size_t)x * 3, cropRowBytes);
            JSAMPROW wp = rowBuf;
            jpeg_write_scanlines(&cinfo, &wp, 1);
        }
    }

    jpeg_finish_decompress(&dinfo);
    jpeg_destroy_decompress(&dinfo);
    dInit = false;
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    cInit = false;
    std::free(rowBuf);
    rowBuf = nullptr;

    // 输出 JPEG 很小（几十 KB）：复制进 jpegData 后释放 libjpeg 的缓冲
    if (!heapCanAlloc((size_t)outLen)) {
        std::free(outBuf);
        oom = true;
        releaseFull();
        return false;
    }
    jpegData.assign(outBuf, outBuf + outLen);
    std::free(outBuf);
    outBuf = nullptr;
    releaseFull();

    width  = w;
    height = h;
    regionX = x; regionY = y; regionW = w; regionH = h;
    return true;
}

// 逐行解码当前裁剪图 → 需要涂黑的行直接 memset → 逐行重新编码，不分配整图像素缓冲。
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

    // 未与当前裁剪区相交 → 直接返回，省掉解码/重编码
    if (lx1 <= 0 || ly1 <= 0 || lx0 >= baseW || ly0 >= baseH) return false;

    jpeg_decompress_struct dinfo;
    jpeg_compress_struct   cinfo;
    JpegErrMgr em;
    uint8_t* volatile rowBuf = nullptr;
    unsigned char* volatile outBuf = nullptr;
    unsigned long volatile outLen = 0;
    volatile bool dInit = false, cInit = false;

    if (setjmp(em.jb)) {
        if (cInit) jpeg_destroy_compress(&cinfo);
        if (dInit) jpeg_destroy_decompress(&dinfo);
        std::free(rowBuf);
        std::free(outBuf);
        oom = true;
        return false;
    }

    dinfo.err = jpeg_std_error(&em.pub);
    em.pub.error_exit = screenshotJpegErrorExit;
    jpeg_create_decompress(&dinfo);
    dInit = true;
    jpeg_mem_src(&dinfo, jpegData.data(), (unsigned long)jpegData.size());
    jpeg_read_header(&dinfo, TRUE);
    dinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&dinfo);

    const int imgW = (int)dinfo.output_width;
    const int imgH = (int)dinfo.output_height;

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
        jpeg_finish_decompress(&dinfo);
        jpeg_destroy_decompress(&dinfo);
        return false;
    }

    rowBuf = allocPixels((size_t)imgW * 3);
    if (!rowBuf) {
        jpeg_destroy_decompress(&dinfo);
        oom = true;
        return false;
    }

    cinfo.err = jpeg_std_error(&em.pub);
    em.pub.error_exit = screenshotJpegErrorExit;
    jpeg_create_compress(&cinfo);
    cInit = true;
    jpeg_mem_dest(&cinfo, (unsigned char**)&outBuf, (unsigned long*)&outLen);
    cinfo.image_width  = (JDIMENSION)imgW;
    cinfo.image_height = (JDIMENSION)imgH;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 70, TRUE);
    cinfo.dct_method = JDCT_IFAST;
    jpeg_start_compress(&cinfo, TRUE);

    const size_t rowBytes = (size_t)(lx1 - lx0) * 3;
    for (int row = 0; row < imgH; row++) {
        JSAMPROW rp = rowBuf;
        jpeg_read_scanlines(&dinfo, &rp, 1);
        if (row >= ly0 && row < ly1) {
            std::memset(rowBuf + (size_t)lx0 * 3, 0, rowBytes);
        }
        JSAMPROW wp = rowBuf;
        jpeg_write_scanlines(&cinfo, &wp, 1);
    }

    jpeg_finish_decompress(&dinfo);
    jpeg_destroy_decompress(&dinfo);
    dInit = false;
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    cInit = false;
    std::free(rowBuf);
    rowBuf = nullptr;

    if (!heapCanAlloc((size_t)outLen)) {
        std::free(outBuf);
        oom = true;
        return false;
    }
    jpegData.assign(outBuf, outBuf + outLen);
    std::free(outBuf);
    return true;
}
