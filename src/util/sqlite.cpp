// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/core.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <util/expected.h>
#include <util/fs.h>
#include <util/sqlite.h>

namespace util::sqlite {

namespace {

// A connection, which each statement shares with its database: the
// connection is closed when the last of them goes.
using connection = std::shared_ptr<sqlite3>;

// A prepared statement. It owns its sqlite3_stmt, and is the only code that
// uses one.
class statement {
  public:
    // The one statement in sql: an error if sql has none, or more than one.
    static util::expected<statement, std::string>
    prepare(connection db, const std::string& sql);

    // Bind one value to each parameter, in order.
    util::expected<void, std::string> bind(const std::vector<value>& params);

    // Run the statement to the end, and return a copy of each row.
    util::expected<std::vector<row>, std::string> rows();

  private:
    statement(connection db, sqlite3_stmt* stmt, std::string sql);

    sqlite3_stmt* get() const;

    // a copy of the value of column c of the current row
    util::expected<value, std::string> column(int c) const;

    // db_ is declared before stmt_, so that the statement is finalized
    // before the connection can close
    connection db_;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt_;
    // the text of the statement, for the messages
    std::string sql_;
};

const char* type_name(const value& v) {
    if (std::holds_alternative<std::monostate>(v)) {
        return "NULL";
    }
    if (std::holds_alternative<std::int64_t>(v)) {
        return "an integer";
    }
    return "text";
}

// Run a script of statements with no parameters and no result.
util::expected<void, std::string> exec(sqlite3* db, const std::string& sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        return util::unexpected{fmt::format("sqlite: {} ({})", msg, sql)};
    }
    return {};
}

// Roll back the transaction, if one is open. SQLite ends the transaction
// itself after some errors: a ROLLBACK would then fail.
void rollback(sqlite3* db) {
    if (sqlite3_get_autocommit(db) == 0) {
        (void)exec(db, "ROLLBACK");
    }
}

// The settings of each connection.
util::expected<void, std::string> configure(sqlite3* db) {
    sqlite3_busy_timeout(db, database::busy_timeout_ms);
    return exec(db, "PRAGMA foreign_keys = ON");
}

//
// statement
//

util::expected<statement, std::string>
statement::prepare(connection db, const std::string& sql) {
    sqlite3* conn = db.get();
    sqlite3_stmt* raw = nullptr;
    const char* tail = nullptr;
    const int rc =
        sqlite3_prepare_v2(conn, sql.data(), int(sql.size()), &raw, &tail);
    // s owns the statement from here, also after an error
    statement s{std::move(db), raw, sql};
    if (rc != SQLITE_OK) {
        return util::unexpected{fmt::format(
            "sqlite: unable to prepare '{}': {}", sql, sqlite3_errmsg(conn))};
    }
    if (!s.get()) {
        return util::unexpected{
            fmt::format("sqlite: '{}' has no statement", sql)};
    }
    // The rest of the text can hold comments and white space, which are not
    // a statement: prepare it to find out if it has one.
    sqlite3_stmt* next = nullptr;
    const int rest_rc = sqlite3_prepare_v2(
        conn, tail, int(sql.data() + sql.size() - tail), &next, nullptr);
    const bool more = next != nullptr;
    sqlite3_finalize(next);
    if (rest_rc != SQLITE_OK || more) {
        return util::unexpected{fmt::format(
            "sqlite: '{}' has more than one statement: use exec", sql)};
    }
    return s;
}

util::expected<void, std::string>
statement::bind(const std::vector<value>& params) {
    const int n = sqlite3_bind_parameter_count(get());
    if (std::size_t(n) != params.size()) {
        return util::unexpected{fmt::format(
            "sqlite: '{}' has {} parameters, and {} values were given", sql_, n,
            params.size())};
    }
    for (int i = 0; i < n; ++i) {
        const auto& p = params[i];
        int rc;
        if (auto s = std::get_if<std::string>(&p)) {
            rc = sqlite3_bind_text(get(), i + 1, s->data(), int(s->size()),
                                   SQLITE_TRANSIENT);
        } else if (auto v = std::get_if<std::int64_t>(&p)) {
            rc = sqlite3_bind_int64(get(), i + 1, *v);
        } else {
            rc = sqlite3_bind_null(get(), i + 1);
        }
        if (rc != SQLITE_OK) {
            return util::unexpected{
                fmt::format("sqlite: unable to bind parameter {} of '{}': {}",
                            i + 1, sql_, sqlite3_errmsg(db_.get()))};
        }
    }
    return {};
}

// The values are copied before the next step: SQLite keeps the text and the
// blob of a column only until then.
util::expected<std::vector<row>, std::string> statement::rows() {
    const int ncol = sqlite3_column_count(get());
    std::vector<std::string> names;
    names.reserve(ncol);
    for (int c = 0; c < ncol; ++c) {
        names.emplace_back(sqlite3_column_name(get(), c));
    }

    std::vector<row> result;
    int rc;
    while ((rc = sqlite3_step(get())) == SQLITE_ROW) {
        row r{names, {}};
        r.values.reserve(ncol);
        for (int c = 0; c < ncol; ++c) {
            auto v = column(c);
            if (!v) {
                return util::unexpected{
                    fmt::format("sqlite: '{}': the column '{}' {}", sql_,
                                names[c], v.error())};
            }
            r.values.push_back(std::move(*v));
        }
        result.push_back(std::move(r));
    }
    if (rc != SQLITE_DONE) {
        return util::unexpected{
            fmt::format("sqlite: '{}': {}", sql_, sqlite3_errmsg(db_.get()))};
    }
    return result;
}

statement::statement(connection db, sqlite3_stmt* stmt, std::string sql)
    : db_(std::move(db)), stmt_(stmt, sqlite3_finalize), sql_(std::move(sql)) {
}

sqlite3_stmt* statement::get() const {
    return stmt_.get();
}

util::expected<value, std::string> statement::column(int c) const {
    switch (sqlite3_column_type(get(), c)) {
    case SQLITE_INTEGER:
        return value{std::int64_t(sqlite3_column_int64(get(), c))};
    case SQLITE_NULL:
        return value{std::monostate{}};
    case SQLITE_TEXT: {
        // the pointer first, then the size: see sqlite3_column_bytes
        auto p = reinterpret_cast<const char*>(sqlite3_column_text(get(), c));
        auto n = std::size_t(sqlite3_column_bytes(get(), c));
        return value{p ? std::string(p, n) : std::string{}};
    }
    case SQLITE_BLOB: {
        auto p = static_cast<const char*>(sqlite3_column_blob(get(), c));
        auto n = std::size_t(sqlite3_column_bytes(get(), c));
        return value{p ? std::string(p, n) : std::string{}};
    }
    default:
        return util::unexpected{std::string{
            "holds a floating point number, which uenv does not use"}};
    }
}

} // namespace

//
// row
//

util::expected<const value*, std::string>
row::find(std::string_view column) const {
    auto it = std::find(names.begin(), names.end(), column);
    if (it == names.end()) {
        return util::unexpected{
            fmt::format("the result has no column '{}'", column)};
    }
    return &values[std::distance(names.begin(), it)];
}

util::expected<std::string, std::string>
row::text(std::string_view column) const {
    auto v = find(column);
    if (!v) {
        return util::unexpected{v.error()};
    }
    if (auto s = std::get_if<std::string>(*v)) {
        return *s;
    }
    return util::unexpected{fmt::format("the column '{}' holds {}, not text",
                                        column, type_name(**v))};
}

util::expected<std::optional<std::string>, std::string>
row::optional_text(std::string_view column) const {
    auto v = find(column);
    if (!v) {
        return util::unexpected{v.error()};
    }
    if (std::holds_alternative<std::monostate>(**v)) {
        return std::optional<std::string>{};
    }
    if (auto s = std::get_if<std::string>(*v)) {
        return std::optional<std::string>{*s};
    }
    return util::unexpected{fmt::format("the column '{}' holds {}, not text",
                                        column, type_name(**v))};
}

util::expected<std::int64_t, std::string>
row::integer(std::string_view column) const {
    auto v = find(column);
    if (!v) {
        return util::unexpected{v.error()};
    }
    if (auto i = std::get_if<std::int64_t>(*v)) {
        return *i;
    }
    return util::unexpected{fmt::format(
        "the column '{}' holds {}, not an integer", column, type_name(**v))};
}

//
// database
//

struct database_impl {
    connection db;
};

database::database(std::unique_ptr<database_impl> impl)
    : impl_(std::move(impl)) {
}
database::database(database&&) noexcept = default;
database& database::operator=(database&&) noexcept = default;
database::~database() = default;

util::expected<database, std::string>
database::open(const std::filesystem::path& path, open_mode mode) {
    // SQLite gives the same message for each reason that it can not open a
    // file, so test for the most frequent one first
    if (mode != open_mode::create && !util::path_exists(path)) {
        return util::unexpected{
            fmt::format("the database {} does not exist", path)};
    }

    const int flags = mode == open_mode::readonly ? SQLITE_OPEN_READONLY
                      : mode == open_mode::readwrite
                          ? SQLITE_OPEN_READWRITE
                          : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &raw, flags, nullptr);
    // the handle exists after an error too, except if there was no memory
    connection db(raw, sqlite3_close_v2);
    if (rc != SQLITE_OK) {
        return util::unexpected{
            fmt::format("unable to open the database {}: {}", path,
                        raw ? sqlite3_errmsg(raw) : sqlite3_errstr(rc))};
    }
    // SQLite opens a file that it can not write read-only, without an error
    if (mode != open_mode::readonly && sqlite3_db_readonly(raw, "main") == 1) {
        return util::unexpected{
            fmt::format("the database {} is read only", path)};
    }
    if (auto r = configure(raw); !r) {
        return util::unexpected{
            fmt::format("the database {}: {}", path, r.error())};
    }
    spdlog::debug("sqlite: opened {} ({})", path,
                  mode == open_mode::readonly ? "read only" : "read and write");
    return database{std::make_unique<database_impl>(std::move(db))};
}

util::expected<database, std::string> database::open_memory() {
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(
        ":memory:", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    connection db(raw, sqlite3_close_v2);
    if (rc != SQLITE_OK) {
        return util::unexpected{
            fmt::format("unable to open a database in memory: {}",
                        raw ? sqlite3_errmsg(raw) : sqlite3_errstr(rc))};
    }
    if (auto r = configure(raw); !r) {
        return util::unexpected{r.error()};
    }
    return database{std::make_unique<database_impl>(std::move(db))};
}

util::expected<void, std::string> database::exec(const std::string& sql) {
    return sqlite::exec(impl_->db.get(), sql);
}

util::expected<std::vector<row>, std::string>
database::query(const std::string& sql, const std::vector<value>& params) {
    auto stmt = statement::prepare(impl_->db, sql);
    if (!stmt) {
        return util::unexpected{stmt.error()};
    }
    if (auto r = stmt->bind(params); !r) {
        return util::unexpected{r.error()};
    }
    return stmt->rows();
}

util::expected<std::uint32_t, std::string> database::user_version() {
    auto r = query("PRAGMA user_version");
    if (!r) {
        return util::unexpected{r.error()};
    }
    if (r->size() != 1) {
        return util::unexpected{
            std::string{"sqlite: PRAGMA user_version gave no result"}};
    }
    auto v = r->front().integer("user_version");
    if (!v) {
        return util::unexpected{v.error()};
    }
    if (*v < 0 || *v > std::int64_t(max_user_version)) {
        return util::unexpected{fmt::format(
            "sqlite: the database has the layout version {}, which is not "
            "valid",
            *v)};
    }
    return std::uint32_t(*v);
}

util::expected<void, std::string> database::set_user_version(std::uint32_t v) {
    if (v > max_user_version) {
        return util::unexpected{
            fmt::format("sqlite: the layout version {} is larger than {}", v,
                        max_user_version)};
    }
    // a PRAGMA can not have a bound parameter: v is an integer, so the text
    // of the statement is safe
    return exec(fmt::format("PRAGMA user_version = {}", v));
}

util::expected<void, std::string>
database::transaction(const transaction_body& body) {
    sqlite3* db = impl_->db.get();
    if (auto r = sqlite::exec(db, "BEGIN IMMEDIATE"); !r) {
        return r;
    }
    util::expected<void, std::string> result;
    try {
        result = body();
    } catch (...) {
        rollback(db);
        throw;
    }
    if (!result) {
        rollback(db);
        return result;
    }
    if (auto r = sqlite::exec(db, "COMMIT"); !r) {
        rollback(db);
        return r;
    }
    return {};
}

} // namespace util::sqlite
