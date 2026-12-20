#pragma once
// 显示层/截图访问串行化：
// 主线程渲染（framebufferBegin/End → nwindow/bq/parcel/nvhost fence）
// 与后台翻译线程的 capssc 截屏不能同时进行，否则 23.x 固件下长时间运行后
// 主线程会在显示层 IPC 等待处随机 Instruction Abort（2168-0001）。
//
// 之前用两个 atomic<bool> 互相轮询（waitRenderIdle/waitCaptureIdle），存在 TOCTOU 竞态：
//   截图线程 waitRenderIdle() 看到 renderFrameActive==false 准备返回，
//   主线程 waitCaptureIdle() 也看到 captureOpActive==false 准备返回，
//   两边随后各自置位 → 同时进入显示层 IPC → 冲突。
// 改用一把真正的互斥锁，两个线程拿同一把锁，彻底消除竞态窗口。
#include <mutex>
#include <switch.h>

namespace tnsync {

inline std::mutex g_displayMutex;

struct DisplayLock {
    DisplayLock()  { g_displayMutex.lock(); }
    ~DisplayLock() { g_displayMutex.unlock(); }
    DisplayLock(const DisplayLock&) = delete;
    DisplayLock& operator=(const DisplayLock&) = delete;
};

// 兼容旧调用点：这两个函数变成 no-op，实际互斥由 DisplayLock 完成。
inline void waitRenderIdle()  {}
inline void waitCaptureIdle() {}

} // namespace tnsync
