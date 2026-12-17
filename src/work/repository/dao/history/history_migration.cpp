/**
 * @file history_migration.cpp
 * @brief 历史迁移、SQL 指纹与启动一致性检查
 * @author Kewin Li
 */
#include "dao/history/history_migration.h"

#include "base/sha256.h"
#include "base/time_stamp.h"
#include "history_schema.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace kit_dao {
namespace {

struct DatabaseDeleter
{
    void operator()(sqlite3* db) const noexcept { sqlite3_close_v2(db); }
};

struct StatementDeleter
{
    void operator()(sqlite3_stmt* statement) const noexcept { sqlite3_finalize(statement); }
};

using Statement = std::unique_ptr<sqlite3_stmt, StatementDeleter>;

void Execute(sqlite3* db, const char* sql)
{
    char* detail = nullptr;
    const int result = sqlite3_exec(db, sql, nullptr, nullptr, &detail);
    std::unique_ptr<char, decltype(&sqlite3_free)> message(detail, sqlite3_free);
    if(result != SQLITE_OK)
    {
        throw std::runtime_error(detail ? detail : sqlite3_errmsg(db));
    }
}

Statement Prepare(sqlite3* db, const char* sql)
{
    sqlite3_stmt* raw = nullptr;
    const int result = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    Statement owner(raw);
    if(result != SQLITE_OK) { throw std::runtime_error(sqlite3_errmsg(db)); }
    return owner;
}

std::string Text(sqlite3_stmt* row, int index)
{
    const auto* data = reinterpret_cast<const char*>(sqlite3_column_text(row, index));
    if(!data) { throw std::runtime_error("migration metadata is null or unreadable"); }
    return std::string(data, static_cast<size_t>(sqlite3_column_bytes(row, index)));
}

void RefuseConfigurationDatabase(sqlite3* db)
{
    auto tables = Prepare(db, "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'");
    int result;
    while((result = sqlite3_step(tables.get())) == SQLITE_ROW)
    {
        const auto name = Text(tables.get(), 0);
        if(name != "history_schema_migrations" && name.compare(0, 12, "interaction_") != 0)
        {
            throw std::runtime_error("history database contains non-history tables; refusing configuration database");
        }
    }
    if(result != SQLITE_DONE) { throw std::runtime_error(sqlite3_errmsg(db)); }
}

void VerifyDatabase(sqlite3* db)
{
    auto json = Prepare(db, "SELECT json_valid('[]')");
    if(sqlite3_step(json.get()) != SQLITE_ROW || sqlite3_column_int(json.get(), 0) != 1)
    {
        throw std::runtime_error("SQLite JSON support is required for history");
    }
    auto integrity = Prepare(db, "PRAGMA integrity_check");
    if(sqlite3_step(integrity.get()) != SQLITE_ROW || Text(integrity.get(), 0) != "ok")
    {
        throw std::runtime_error("history database integrity check failed");
    }
    auto foreign_keys = Prepare(db, "PRAGMA foreign_key_check");
    if(sqlite3_step(foreign_keys.get()) != SQLITE_DONE)
    {
        throw std::runtime_error("history database foreign key check failed");
    }
}

} // namespace

const std::vector<HistoryMigration>& HistoryMigrations()
{
    static const std::vector<HistoryMigration> migrations{
        {1, "initial recording history schema", kInitialHistorySchema},
        {2, "freeze archive session and gap metadata with export snapshot",
            "ALTER TABLE interaction_export_jobs ADD COLUMN archive_snapshot_json TEXT "
            "CHECK(archive_snapshot_json IS NULL OR json_valid(archive_snapshot_json));"},
    };
    return migrations;
}

bool ApplyHistoryMigrations(const std::string& db_path, std::string& error,
                           const std::vector<HistoryMigration>& migrations)
{
    error.clear();
    std::unique_ptr<sqlite3, DatabaseDeleter> database;
    bool in_transaction = false;
    try
    {
        int64_t previous = 0;
        for(const auto& migration : migrations)
        {
            if(migration.version <= previous || !migration.sql || !migration.description)
            {
                throw std::invalid_argument("history migrations must have increasing positive versions and SQL");
            }
            previous = migration.version;
        }
        if(db_path.empty()) { throw std::invalid_argument("history database path is required"); }
        sqlite3* raw = nullptr;
        const int opened = sqlite3_open_v2(db_path.c_str(), &raw,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
        database.reset(raw);
        if(opened != SQLITE_OK)
        {
            throw std::runtime_error(raw ? sqlite3_errmsg(raw) : "cannot allocate SQLite handle");
        }
        sqlite3* db = database.get();
        sqlite3_busy_timeout(db, 3000);
        // 在修改 journal/schema 之前拒绝误传入的配置库。
        RefuseConfigurationDatabase(db);
        Execute(db, "PRAGMA foreign_keys=ON; PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA temp_store=MEMORY;");
        Execute(db, "BEGIN IMMEDIATE");
        in_transaction = true;
        Execute(db, "CREATE TABLE IF NOT EXISTS history_schema_migrations("
            "version INTEGER PRIMARY KEY, description TEXT NOT NULL, checksum TEXT NOT NULL, applied_at_ms INTEGER NOT NULL)");
        std::vector<int64_t> applied;
        {
            auto rows = Prepare(db, "SELECT version,checksum FROM history_schema_migrations ORDER BY version");
            int result;
            while((result = sqlite3_step(rows.get())) == SQLITE_ROW)
            {
                const auto version = sqlite3_column_int64(rows.get(), 0);
                const auto found = std::find_if(migrations.begin(), migrations.end(), [version](const HistoryMigration& item) {
                    return item.version == version;
                });
                if(found == migrations.end())
                {
                    throw std::runtime_error("history schema version is newer than or unknown to this application");
                }
                if(Text(rows.get(), 1) != kit_muduo::Sha256Stream::HexOf(found->sql, std::strlen(found->sql)))
                {
                    throw std::runtime_error("applied history migration checksum mismatch");
                }
                applied.push_back(version);
            }
            if(result != SQLITE_DONE) { throw std::runtime_error(sqlite3_errmsg(db)); }
        }
        for(size_t index = 0; index < applied.size(); ++index)
        {
            if(index >= migrations.size() || migrations[index].version != applied[index])
            {
                throw std::runtime_error("history migration versions contain a gap");
            }
        }
        for(size_t index = applied.size(); index < migrations.size(); ++index)
        {
            const auto& migration = migrations[index];
            Execute(db, migration.sql);
            auto record = Prepare(db,
                "INSERT INTO history_schema_migrations(version,description,checksum,applied_at_ms) VALUES(?,?,?,?)");
            const auto checksum = kit_muduo::Sha256Stream::HexOf(migration.sql, std::strlen(migration.sql));
            if(sqlite3_bind_int64(record.get(), 1, migration.version) != SQLITE_OK
               || sqlite3_bind_text(record.get(), 2, migration.description, -1, SQLITE_TRANSIENT) != SQLITE_OK
               || sqlite3_bind_text(record.get(), 3, checksum.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK
               || sqlite3_bind_int64(record.get(), 4, kit_muduo::TimeStamp::NowMs()) != SQLITE_OK
               || sqlite3_step(record.get()) != SQLITE_DONE)
            {
                throw std::runtime_error(sqlite3_errmsg(db));
            }
        }
        VerifyDatabase(db);
        Execute(db, "COMMIT");
        in_transaction = false;
        return true;
    }
    catch(const std::exception& failure)
    {
        if(database && in_transaction) { sqlite3_exec(database.get(), "ROLLBACK", nullptr, nullptr, nullptr); }
        error = failure.what();
        return false;
    }
}

} // namespace kit_dao
