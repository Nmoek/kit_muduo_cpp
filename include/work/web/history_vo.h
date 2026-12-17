/** @brief 历史 API VO，隐藏对象位置/key 和本地路径。 */
#ifndef __KIT_HISTORY_VO_H__
#define __KIT_HISTORY_VO_H__
#include "domain/history/history.h"
namespace kit_domain {
nlohmann::json HistoryJson(const HistorySession& value);
nlohmann::json HistoryJson(const HistorySessionGap& value);
nlohmann::json HistoryJson(const HistoryRecordSummary& value);
nlohmann::json HistoryJson(const HistoryDetail& value);
nlohmann::json HistoryJson(const HistoryPage& value);
nlohmann::json HistoryJson(const HistoryExportJob& value);
nlohmann::json HistoryJson(const HistoryCapacity& value);
nlohmann::json HistoryJson(const NotificationSummary& value);
}
#endif
