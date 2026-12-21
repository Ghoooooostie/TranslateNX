#pragma once
#include <string>

// 二维码网页配置服务：在 Switch 上起一个极简 HTTP 服务（仅局域网），
// 手机扫码打开页面 → 读取当前 config.ini → 修改 API/模型 → 保存回 Switch。
namespace WebConfig {

// 启动服务并生成二维码内容；成功返回 true，url 输出 http://<switch-ip>:<port>/<token>/
bool start(std::string& outUrl);
void stop();

// 在 GUI 的 update() 里轮询（非阻塞）：接收 HTTP 请求并响应
void poll();

// 网页保存过配置后返回一次 true（主线程据此重新 load g_config）
bool takeSaved();

// 最近一次启动失败原因（仅诊断/界面显示）
const char* lastError();

// 当前二维码矩阵（true=黑块）；qrSize()==0 表示未生成
int qrSize();
bool qrModule(int x, int y);

} // namespace WebConfig
