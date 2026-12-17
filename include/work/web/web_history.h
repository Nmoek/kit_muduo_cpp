/** @brief 历史路由、权限与有限异步下载适配。 */
#ifndef __KIT_WEB_HISTORY_H__
#define __KIT_WEB_HISTORY_H__
#include "service/svc_history.h"
#include "net/http/http_server.h"
namespace kit_domain {
class InteractionHistoryHandler
{
public:
    explicit InteractionHistoryHandler(std::shared_ptr<HistorySvcInterface> service);
    ~InteractionHistoryHandler();
    void RegisterRoutes(std::shared_ptr<kit_muduo::http::HttpServer> server);
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
#endif
