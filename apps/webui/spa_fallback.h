#ifndef DZTRADER_APPS_WEBUI_SPA_FALLBACK_H_
#define DZTRADER_APPS_WEBUI_SPA_FALLBACK_H_

/**
 * @file spa_fallback.h
 * @brief SPA fallback 默认处理器（#1106）
 *
 * 从 `main.cpp` 抽出为独立编译单元，使 fallback 语义可被 handler 级单元测试直接断言
 * （`main.cpp` 不进 dzweb_obj，无法链接进测试二进制）。
 */

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <filesystem>
#include <functional>

namespace dztrader::webui {

/// SPA fallback 处理器签名（与 `drogon::DefaultHandler` 一致）。
using SpaFallbackHandler = std::function<void(
    const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&&)>;

/**
 * @brief 构造 SPA fallback 的默认处理器。
 *
 * 处理器按固定顺序判定（每次调用恰好回调一次）：
 * 1. 路径为 `/api` 或 `/api/` 前缀（任意方法）→ 404 JSON `{"error":"not found"}`；
 * 2. 路径最后一段含 `.`（带扩展名的静态资源路径）→ 404 纯文本 `not found`；
 * 3. 非 GET 方法 → 404 纯文本 `not found`；
 * 4. GET：`frontend_dist/index.html` 存在 → 以文件响应回退（200）；
 *    否则 → 404 纯文本 `frontend not built`（api-only 模式）。
 *
 * 经 `drogon::app().setDefaultHandler(...)` 注册时，它只在控制器路由与静态文件路由都
 * 未命中后执行：已有静态资源继续由 drogon 静态文件路由直接服务，任意段数的前端路由
 * 都能回退到 index.html（#1106）。
 *
 * @param frontend_dist 前端构建产物目录（dzweb 可执行文件同级的 `web/`）
 * @return 捕获 `frontend_dist` 拷贝的默认处理器
 */
SpaFallbackHandler make_spa_fallback_handler(std::filesystem::path frontend_dist);

}  // namespace dztrader::webui

#endif  // DZTRADER_APPS_WEBUI_SPA_FALLBACK_H_
