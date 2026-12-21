#pragma once
#include <string>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <vector>

struct Screenshot {
    // 最终要上传 OCR 的 JPEG（capture 后为空，regionCrop/materialize 之后填充）。
    std::vector<uint8_t> jpegData;
    int width  = 1280;
    int height = 720;

    // regionCrop() 裁剪后，记录被裁剪区域在原整图(1280x720)中的像素偏移，
    // 供 OCR 识别结果从"小图坐标"还原回"整图坐标"。未裁剪时为整图。
    int regionX = 0;
    int regionY = 0;
    int regionW = 1280;
    int regionH = 720;

    // 最近一次分配/解码失败（失败时不会崩溃，调用方跳过本轮而不是继续上传）。
    bool oom = false;

    // 最近一次 capture() 失败原因（诊断日志用）
    const char* failReason = nullptr;
    uint32_t    failRc     = 0;
    size_t      failSize   = 0;

    Screenshot() = default;
    ~Screenshot() { releaseFull(); }
    Screenshot(const Screenshot&) = delete;
    Screenshot& operator=(const Screenshot&) = delete;
    Screenshot(Screenshot&& o) noexcept { moveFrom(o); }
    Screenshot& operator=(Screenshot&& o) noexcept {
        if (this != &o) { releaseFull(); moveFrom(o); }
        return *this;
    }

    // capture 之后是否拿到了图像（整图原始缓冲 或 最终 JPEG 之一存在）。
    bool hasImage() const { return fullBuf_ != nullptr || !jpegData.empty(); }

    // 把整图原始 JPEG 搬进 jpegData（未做裁剪的路径用），并释放原始缓冲。
    void materialize();

    // 按归一化区域(相对 1280x720)裁剪并重编码为 JPEG。
    // 裁剪后 jpegData/width/height 变成小图，regionX/Y/W/H 记录原图偏移。
    // 返回 true 表示确实裁剪了（false 表示区域覆盖全图、未裁剪）。
    bool regionCrop(float rx, float ry, float rw, float rh);

    // 把整图归一化矩形(nx,ny,nw,nh 相对 1280x720)在当前裁剪图上涂黑（排除自己画的译文区，避免 OCR 自我循环）。
    // 与当前裁剪区域无交集时直接返回 false，不做解码/重编码。
    bool maskNormalizedRect(float nx, float ny, float nw, float nh);

    // ── capture() 写入整图 JPEG 缓冲用（malloc 所有权移交给 Screenshot）
    void setFull(uint8_t* buf, size_t len) {
        releaseFull();
        fullBuf_ = buf;
        fullLen_ = len;
    }
    uint8_t* fullData() const { return fullBuf_; }
    size_t   fullSize() const { return fullLen_; }
    void releaseFull() {
        if (fullBuf_) { std::free(fullBuf_); fullBuf_ = nullptr; fullLen_ = 0; }
    }

private:
    uint8_t* fullBuf_ = nullptr;
    size_t   fullLen_ = 0;

    void moveFrom(Screenshot& o) noexcept {
        jpegData = std::move(o.jpegData);
        width = o.width; height = o.height;
        regionX = o.regionX; regionY = o.regionY; regionW = o.regionW; regionH = o.regionH;
        oom = o.oom;
        failReason = o.failReason; failRc = o.failRc; failSize = o.failSize;
        fullBuf_ = o.fullBuf_; fullLen_ = o.fullLen_;
        o.fullBuf_ = nullptr; o.fullLen_ = 0;
    }
};

namespace ScreenshotCapture {
    // Ekranın şu anki görüntüsünü JPEG olarak alır.
    // quality: 1-100 arası JPEG kalitesi (60-70 önerilen — RAM tasarrufu)
    // Dönüş: hasImage()==true → 成功；否则看 failReason / failRc / failSize
    Screenshot capture(int quality = 65, bool displayLockHeld = false);
}
