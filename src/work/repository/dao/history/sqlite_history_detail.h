/**
 * @brief 历史 DAO 内部的预编译语句和存储行映射；不向业务层暴露 SQL
 */
#ifndef __KIT_SQLITE_HISTORY_DETAIL_H__
#define __KIT_SQLITE_HISTORY_DETAIL_H__

#include "dao/history/history.h"

#include <sqlite3.h>

#include <memory>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <variant>

namespace kit_dao::history_sql {

class Error: public std::runtime_error
{
public:
    explicit Error(sqlite3* db):std::runtime_error(sqlite3_errmsg(db)), code(sqlite3_extended_errcode(db)) { }
    int code;
};

using Value = std::variant<std::nullptr_t, int64_t, std::string>;
using Params = std::vector<Value>;

inline Value Param(const std::string& value) { return value; }
inline Value Param(const char* value) { return std::string(value); }
inline Value Param(int64_t value) { return value; }
template<class T> Value Param(const std::optional<T>& value)
{
    return value ? Param(*value) : Value{nullptr};
}

class Statement
{
public:
    Statement(sqlite3* db, const std::string& sql, const Params& params = {}):db_(db)
    {
        sqlite3_stmt* raw = nullptr;
        const int result = sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr);
        statement_.reset(raw);
        if(result != SQLITE_OK) { throw Error(db); }
        if(sqlite3_bind_parameter_count(raw) != static_cast<int>(params.size()))
        {
            throw std::logic_error("history SQL parameter count mismatch");
        }
        for(size_t i = 0; i < params.size(); ++i)
        {
            const int bound = std::visit([raw, i](const auto& item) {
                using T = std::decay_t<decltype(item)>;
                const int index = static_cast<int>(i + 1);
                if constexpr(std::is_same_v<T, std::nullptr_t>) { return sqlite3_bind_null(raw, index); }
                else if constexpr(std::is_same_v<T, int64_t>) { return sqlite3_bind_int64(raw, index, item); }
                else { return sqlite3_bind_text64(raw, index, item.data(), item.size(), SQLITE_TRANSIENT, SQLITE_UTF8); }
            }, params[i]);
            if(bound != SQLITE_OK) { throw Error(db); }
        }
    }

    bool Next()
    {
        const int result = sqlite3_step(statement_.get());
        if(result == SQLITE_ROW) { return true; }
        if(result == SQLITE_DONE) { return false; }
        throw Error(db_);
    }
    sqlite3_stmt* get() const { return statement_.get(); }
private:
    struct Deleter { void operator()(sqlite3_stmt* value) const { sqlite3_finalize(value); } };
    sqlite3* db_;
    std::unique_ptr<sqlite3_stmt, Deleter> statement_;
};

inline void Execute(sqlite3* db, const std::string& sql, const Params& params = {})
{
    Statement statement(db, sql, params);
    if(statement.Next()) { throw std::logic_error("expected statement without result rows"); }
}

template<class T> struct IsOptional: std::false_type { };
template<class T> struct IsOptional<std::optional<T>>: std::true_type { using Type = T; };

template<class T> T Column(sqlite3_stmt* row, int index)
{
    if constexpr(IsOptional<T>::value)
    {
        if(sqlite3_column_type(row, index) == SQLITE_NULL) { return std::nullopt; }
        return Column<typename IsOptional<T>::Type>(row, index);
    }
    else
    {
        if(sqlite3_column_type(row, index) == SQLITE_NULL)
        {
            throw std::runtime_error("unexpected NULL in required history column");
        }
        if constexpr(std::is_same_v<T, std::string>)
        {
            const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(row, index));
            if(!text) { throw std::runtime_error("cannot read history text column"); }
            return std::string(text, static_cast<size_t>(sqlite3_column_bytes(row, index)));
        }
        else { return static_cast<T>(sqlite3_column_int64(row, index)); }
    }
}

template<class T> struct Row;

template<class T> std::string Columns(const std::string& alias = {})
{
    const std::string source = Row<T>::columns;
    if(alias.empty()) { return source; }
    std::string result;
    size_t start = 0;
    for(;;)
    {
        const size_t comma = source.find(',', start);
        if(!result.empty()) { result += ','; }
        result += alias + '.' + source.substr(start, comma == std::string::npos ? comma : comma - start);
        if(comma == std::string::npos) { return result; }
        start = comma + 1;
    }
}

template<class T> T ReadRow(sqlite3_stmt* statement)
{
    T result;
    auto fields = Row<T>::Fields(result);
    int index = 0;
    std::apply([&](auto&... field) {
        ((field = Column<std::decay_t<decltype(field)>>(statement, index++)), ...);
    }, fields);
    return result;
}

template<class T> Params Parameters(const T& row)
{
    Params result;
    std::apply([&](const auto&... value) { (result.push_back(Param(value)), ...); }, Row<T>::Fields(row));
    return result;
}

template<class T> bool Equal(const T& first, const T& second)
{
    return Row<T>::Fields(first) == Row<T>::Fields(second);
}

template<class T> void Insert(sqlite3* db, const T& row)
{
    const auto params = Parameters(row);
    std::string placeholders;
    for(size_t i = 0; i < params.size(); ++i) { placeholders += i ? ",?" : "?"; }
    Execute(db, "INSERT INTO " + std::string(Row<T>::table) + "(" + Columns<T>() + ") VALUES(" + placeholders + ")", params);
}

template<class T> std::vector<T> Select(sqlite3* db, const std::string& suffix = {}, const Params& params = {})
{
    Statement statement(db, "SELECT " + Columns<T>() + " FROM " + Row<T>::table + " " + suffix, params);
    std::vector<T> result;
    while(statement.Next()) { result.push_back(ReadRow<T>(statement.get())); }
    return result;
}

template<class T> std::optional<T> Find(sqlite3* db, const std::string& id)
{
    auto result = Select<T>(db, "WHERE id=?", {id});
    if(result.empty()) { return std::nullopt; }
    return std::move(result.front());
}

inline int64_t Scalar(sqlite3* db, const std::string& sql, const Params& params = {})
{
    Statement statement(db, sql, params);
    if(!statement.Next()) { throw std::runtime_error("history scalar query returned no row"); }
    return Column<int64_t>(statement.get(), 0);
}

} // namespace kit_dao::history_sql
#endif // __KIT_SQLITE_HISTORY_DETAIL_H__
