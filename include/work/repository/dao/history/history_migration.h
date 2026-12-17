/**
 * @file history_migration.h
 * @brief 独立历史库的有序迁移
 * @author Kewin Li
 */
#ifndef __KIT_HISTORY_MIGRATION_H__
#define __KIT_HISTORY_MIGRATION_H__

#include <cstdint>
#include <string>
#include <vector>

namespace kit_dao {

struct HistoryMigration
{
    int64_t version{0};
    const char* description{""};
    const char* sql{""};
};

const std::vector<HistoryMigration>& HistoryMigrations();

/// @brief 已应用版本的 SQL/checksum 不匹配、版本超前或迁移失败均返回 false。
bool ApplyHistoryMigrations(const std::string& db_path, std::string& error,
    const std::vector<HistoryMigration>& migrations = HistoryMigrations());

} // namespace kit_dao
#endif // __KIT_HISTORY_MIGRATION_H__
