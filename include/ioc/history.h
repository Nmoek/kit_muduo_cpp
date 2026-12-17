#ifndef __KIT_IOC_HISTORY_H__
#define __KIT_IOC_HISTORY_H__
#include "service/history_service.h"
#include "domain/protocol_interaction_hub.h"
namespace kit_domain { class ProjectSvcInterface; }
namespace kit_app {
struct HistoryComponents
{
    std::shared_ptr<kit_domain::HistoryService> service;
    std::shared_ptr<kit_domain::HistoryCaptureSink> capture;
};
HistoryComponents InitHistory(std::shared_ptr<kit_domain::ProjectSvcInterface> projects);
}
#endif
