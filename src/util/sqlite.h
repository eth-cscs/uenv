// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <util/expected.h>

namespace util::sqlite {

// A value that is bound to a parameter, or read from a column. A column that
// holds a BLOB is read as a string. A column that holds a floating point
// number is an error: uenv does not store one.
using value = std::variant<std::monostate, std::int64_t, std::string>;

// One row of the result of a query. The accessors return an error if the
// row has no column with the name, or if the value has a different type:
// that can occur if the database was changed by something other than uenv.
struct row {
    std::vector<std::string> names;
    std::vector<value> values;

    // a TEXT or BLOB value; NULL is an error
    util::expected<std::string, std::string>
    text(std::string_view column) const;
    // a TEXT or BLOB value, or nothing for NULL
    util::expected<std::optional<std::string>, std::string>
    optional_text(std::string_view column) const;
    // an INTEGER value; NULL is an error
    util::expected<std::int64_t, std::string>
    integer(std::string_view column) const;

  private:
    util::expected<const value*, std::string>
    find(std::string_view column) const;
};

// readonly:  open a database that exists, to read only.
// readwrite: open a database that exists, to read and write.
// create:    as readwrite, and create the database if it does not exist.
// A mode that writes is an error if the database can only be read: SQLite
// opens such a file read-only, and there is no silent fallback.
enum class open_mode { readonly, readwrite, create };

struct database_impl;

// A connection to an SQLite database. All values go into a statement as bound
// parameters, never in the text of the SQL.
//
// Each connection waits up to busy_timeout_ms for a lock that another process
// holds, and enforces foreign keys.
class database {
  public:
    static constexpr int busy_timeout_ms = 30000;

    static util::expected<database, std::string>
    open(const std::filesystem::path& path, open_mode mode);
    static util::expected<database, std::string> open_memory();

    database(database&&) noexcept;
    database& operator=(database&&) noexcept;
    ~database();

    // Run a script of one or more statements, with no parameters and no
    // result.
    util::expected<void, std::string> exec(const std::string& sql);

    // Run one statement, with one bound value for each parameter (1-based,
    // in order), and return each row of the result. It is an error if sql
    // has more than one statement, or if the number of values is not the
    // number of parameters.
    util::expected<std::vector<row>, std::string>
    query(const std::string& sql, const std::vector<value>& params = {});

    // The layout version of the database. SQLite stores PRAGMA user_version
    // as a signed 32-bit integer in the header of the file, and does not use
    // it itself. A new database has the version 0. uenv uses the versions
    // 0 to max_user_version. set_user_version refuses a larger value: SQLite
    // would store 0, the version of a new database, without an error.
    // user_version returns an error for a negative value, which only a tool
    // other than uenv can write.
    static constexpr std::uint32_t max_user_version = 0x7fffffff;
    util::expected<std::uint32_t, std::string> user_version();
    util::expected<void, std::string> set_user_version(std::uint32_t v);

    // The work of a transaction: it returns an error to roll back.
    using transaction_body = std::function<util::expected<void, std::string>()>;

    // Run body in a transaction: BEGIN IMMEDIATE, then COMMIT if body
    // returns success. The transaction is rolled back if body returns an
    // error, if body throws (the exception goes on to the caller), or if the
    // COMMIT fails. BEGIN IMMEDIATE takes the write lock at the start, so
    // that two writers can not both read and then fail to write.
    util::expected<void, std::string> transaction(const transaction_body& body);

  private:
    explicit database(std::unique_ptr<database_impl> impl);

    std::unique_ptr<database_impl> impl_;
};

} // namespace util::sqlite
