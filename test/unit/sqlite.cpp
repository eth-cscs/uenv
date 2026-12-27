// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cstdint>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>

#include <unistd.h>

#include <catch2/catch_all.hpp>

#include <util/fs.h>
#include <util/sqlite.h>

namespace fs = std::filesystem;
using util::sqlite::database;
using util::sqlite::open_mode;
using util::sqlite::value;

namespace {

database memory() {
    auto db = database::open_memory();
    REQUIRE(db);
    return std::move(*db);
}

std::int64_t count(database& db, const std::string& table) {
    auto r = db.query("SELECT count(*) AS n FROM " + table);
    REQUIRE(r);
    return r->front().integer("n").value();
}

} // namespace

TEST_CASE("sqlite: open a database file", "[sqlite]") {
    const auto dir = *util::make_temp_dir();
    const auto path = dir / "index.db";

    SECTION("a missing file") {
        for (auto mode : {open_mode::readonly, open_mode::readwrite}) {
            auto db = database::open(path, mode);
            REQUIRE(!db);
            REQUIRE_THAT(db.error(),
                         Catch::Matchers::ContainsSubstring("does not exist"));
        }
        REQUIRE(!fs::exists(path));
    }
    SECTION("create, then open again") {
        {
            auto db = database::open(path, open_mode::create);
            REQUIRE(db);
            REQUIRE(db->exec("CREATE TABLE t (x INTEGER)"));
        }
        REQUIRE(fs::is_regular_file(path));
        // create opens a database that exists
        {
            auto db = database::open(path, open_mode::create);
            REQUIRE(db);
            REQUIRE(db->exec("INSERT INTO t VALUES (1)"));
        }
        {
            auto db = database::open(path, open_mode::readwrite);
            REQUIRE(db);
            REQUIRE(db->exec("INSERT INTO t VALUES (2)"));
            REQUIRE(count(*db, "t") == 2);
        }
    }
    SECTION("readonly does not write") {
        REQUIRE(database::open(path, open_mode::create)
                    ->exec("CREATE TABLE t (x INTEGER)"));
        auto db = database::open(path, open_mode::readonly);
        REQUIRE(db);
        REQUIRE(count(*db, "t") == 0);
        REQUIRE(!db->exec("INSERT INTO t VALUES (1)"));
        REQUIRE(!db->query("INSERT INTO t VALUES (1)"));
    }
    SECTION("a mode that writes refuses a file that can only be read") {
        // root can write a file whatever its mode
        if (geteuid() == 0) {
            SKIP("the test runs as root");
        }
        REQUIRE(database::open(path, open_mode::create)
                    ->exec("CREATE TABLE t (x INTEGER)"));
        fs::permissions(path, fs::perms::owner_read);
        for (auto mode : {open_mode::readwrite, open_mode::create}) {
            auto db = database::open(path, mode);
            REQUIRE(!db);
            REQUIRE_THAT(db.error(),
                         Catch::Matchers::ContainsSubstring("read only"));
        }
        REQUIRE(database::open(path, open_mode::readonly));
    }
    SECTION("a path that is not a database") {
        REQUIRE(util::path_exists(dir));
        auto db = database::open(dir, open_mode::readonly);
        REQUIRE(!db);
    }
}

TEST_CASE("sqlite: foreign keys are enforced", "[sqlite]") {
    const char* schema = R"(
        CREATE TABLE parent (id TEXT PRIMARY KEY);
        CREATE TABLE child (
            parent TEXT NOT NULL REFERENCES parent(id) ON DELETE CASCADE);
    )";
    auto check = [&](database& db) {
        REQUIRE(db.exec(schema));
        REQUIRE(!db.query("INSERT INTO child VALUES (?)", {"missing"}));
        REQUIRE(db.query("INSERT INTO parent VALUES (?)", {"a"}));
        REQUIRE(db.query("INSERT INTO child VALUES (?)", {"a"}));
        REQUIRE(db.query("DELETE FROM parent WHERE id = ?", {"a"}));
        REQUIRE(count(db, "child") == 0);
    };
    SECTION("in memory") {
        auto db = memory();
        check(db);
    }
    SECTION("in a file") {
        auto db =
            database::open(*util::make_temp_dir() / "db", open_mode::create);
        REQUIRE(db);
        check(*db);
    }
}

TEST_CASE("sqlite: exec", "[sqlite]") {
    auto db = memory();
    SECTION("a script with several statements") {
        REQUIRE(db.exec("CREATE TABLE t (x INTEGER);"
                        "INSERT INTO t VALUES (1);"
                        "INSERT INTO t VALUES (2);"));
        REQUIRE(count(db, "t") == 2);
    }
    SECTION("an error names the cause") {
        auto r = db.exec("INSERT INTO missing VALUES (1)");
        REQUIRE(!r);
        REQUIRE_THAT(r.error(),
                     Catch::Matchers::ContainsSubstring("no such table"));
    }
}

TEST_CASE("sqlite: bound values", "[sqlite]") {
    auto db = memory();
    REQUIRE(db.exec("CREATE TABLE t (s TEXT, n INTEGER)"));

    const std::int64_t min = std::numeric_limits<std::int64_t>::min();
    const std::int64_t max = std::numeric_limits<std::int64_t>::max();
    const std::string quotes = R"(it's "x"; DROP TABLE t; --)";
    const std::string nul("a\0b", 3);
    const std::string utf8 = "\xc3\xb6\xf0\x9f\x98\x80";
    for (auto& [s, n] : std::vector<std::pair<std::string, std::int64_t>>{
             {quotes, min}, {nul, max}, {utf8, 0}, {"", -1}}) {
        REQUIRE(db.query("INSERT INTO t VALUES (?, ?)", {s, n}));
        auto rows = db.query("SELECT s, n FROM t WHERE s = ?", {s});
        REQUIRE(rows);
        REQUIRE(rows->size() == 1);
        REQUIRE(rows->front().text("s").value() == s);
        REQUIRE(rows->front().integer("n").value() == n);
    }
    REQUIRE(count(db, "t") == 4);

    SECTION("NULL") {
        REQUIRE(db.query("INSERT INTO t VALUES (?, ?)", {std::monostate{}, 7}));
        auto rows = db.query("SELECT s FROM t WHERE n = ?", {7});
        REQUIRE(rows);
        REQUIRE(rows->front().optional_text("s").value() == std::nullopt);
    }
}

TEST_CASE("sqlite: the types of columns", "[sqlite]") {
    auto db = memory();
    auto rows = db.query("SELECT 1 AS i, 'x' AS t, NULL AS n, X'00ff' AS b");
    REQUIRE(rows);
    REQUIRE(rows->size() == 1);
    const auto& r = rows->front();

    REQUIRE(r.integer("i").value() == 1);
    REQUIRE(r.text("t").value() == "x");
    REQUIRE(r.optional_text("t").value() == "x");
    REQUIRE(r.optional_text("n").value() == std::nullopt);
    REQUIRE(r.text("b").value() == std::string("\x00\xff", 2));

    // no conversion between types
    REQUIRE_THAT(r.text("i").error(), Catch::Matchers::ContainsSubstring(
                                          "holds an integer, not text"));
    REQUIRE_THAT(r.integer("t").error(),
                 Catch::Matchers::ContainsSubstring("holds text"));
    REQUIRE_THAT(r.text("n").error(),
                 Catch::Matchers::ContainsSubstring("holds NULL"));
    REQUIRE_THAT(r.integer("n").error(),
                 Catch::Matchers::ContainsSubstring("holds NULL"));
    REQUIRE(!r.optional_text("i"));

    // a column that the result does not have
    REQUIRE_THAT(r.text("missing").error(),
                 Catch::Matchers::ContainsSubstring("no column 'missing'"));

    // uenv stores no floating point numbers
    auto real = db.query("SELECT 1.5 AS x");
    REQUIRE(!real);
    REQUIRE_THAT(real.error(),
                 Catch::Matchers::ContainsSubstring("floating point"));

    // an empty result
    auto none = db.query("SELECT 1 AS x WHERE 0");
    REQUIRE(none);
    REQUIRE(none->empty());
}

TEST_CASE("sqlite: query takes one statement", "[sqlite]") {
    auto db = memory();
    REQUIRE(db.exec("CREATE TABLE t (x INTEGER)"));

    auto two = db.query("INSERT INTO t VALUES (1); INSERT INTO t VALUES (2)");
    REQUIRE(!two);
    REQUIRE_THAT(two.error(),
                 Catch::Matchers::ContainsSubstring("more than one statement"));
    // nothing ran
    REQUIRE(count(db, "t") == 0);

    // white space and comments after the statement are not a statement
    REQUIRE(db.query("INSERT INTO t VALUES (1);  \n -- a comment\n"));
    REQUIRE(db.query("INSERT INTO t VALUES (2) /* a comment */"));
    REQUIRE(count(db, "t") == 2);

    REQUIRE(!db.query(""));
    REQUIRE(!db.query("-- only a comment"));
    REQUIRE(!db.query("SELECT * FROM missing"));
    REQUIRE(!db.query("SELEKT 1"));
}

TEST_CASE("sqlite: query takes one value for each parameter", "[sqlite]") {
    auto db = memory();
    REQUIRE(db.exec("CREATE TABLE t (x INTEGER, y INTEGER)"));

    auto few = db.query("INSERT INTO t VALUES (?, ?)", {1});
    REQUIRE(!few);
    REQUIRE_THAT(few.error(), Catch::Matchers::ContainsSubstring(
                                  "has 2 parameters, and 1 values were given"));
    REQUIRE(!db.query("INSERT INTO t VALUES (?, ?)", {1, 2, 3}));
    REQUIRE(!db.query("SELECT * FROM t", {1}));
    REQUIRE(count(db, "t") == 0);

    REQUIRE(db.query("INSERT INTO t VALUES (?, ?)", {1, 2}));
    REQUIRE(count(db, "t") == 1);
}

TEST_CASE("sqlite: user_version", "[sqlite]") {
    const auto path = *util::make_temp_dir() / "index.db";
    {
        auto db = database::open(path, open_mode::create);
        REQUIRE(db);
        REQUIRE(db->user_version().value() == 0);
        REQUIRE(db->set_user_version(42));
        REQUIRE(db->user_version().value() == 42);
    }
    auto db = database::open(path, open_mode::readonly);
    REQUIRE(db);
    REQUIRE(db->user_version().value() == 42);
}

TEST_CASE("sqlite: the range of user_version", "[sqlite]") {
    auto db = memory();
    constexpr auto max = database::max_user_version;

    REQUIRE(db.set_user_version(max));
    REQUIRE(db.user_version().value() == max);

    // SQLite would store 0, which is the version of a new database
    auto big = db.set_user_version(max + 1);
    REQUIRE(!big);
    REQUIRE_THAT(big.error(), Catch::Matchers::ContainsSubstring("larger"));
    REQUIRE(db.user_version().value() == max);

    // a negative version, which another tool can write
    REQUIRE(db.exec("PRAGMA user_version = -1"));
    auto neg = db.user_version();
    REQUIRE(!neg);
    REQUIRE_THAT(neg.error(), Catch::Matchers::ContainsSubstring("-1"));
}

TEST_CASE("sqlite: transactions", "[sqlite]") {
    auto db = memory();
    REQUIRE(db.exec("CREATE TABLE t (x INTEGER)"));
    auto insert = [&](std::int64_t x) {
        return db.query("INSERT INTO t VALUES (?)", {x});
    };
    using result = util::expected<void, std::string>;

    SECTION("commit") {
        REQUIRE(db.transaction([&]() -> result {
            REQUIRE(insert(1));
            REQUIRE(insert(2));
            return {};
        }));
        REQUIRE(count(db, "t") == 2);
    }
    SECTION("an error rolls back") {
        auto r = db.transaction([&]() -> result {
            REQUIRE(insert(1));
            return util::unexpected{std::string{"stop"}};
        });
        REQUIRE(!r);
        REQUIRE(r.error() == "stop");
        REQUIRE(count(db, "t") == 0);
    }
    SECTION("an exception rolls back, and goes on to the caller") {
        REQUIRE_THROWS_AS(db.transaction([&]() -> result {
            REQUIRE(insert(1));
            throw std::runtime_error("stop");
        }),
                          std::runtime_error);
        REQUIRE(count(db, "t") == 0);
    }
    SECTION("a COMMIT that fails rolls back") {
        // a deferred foreign key is checked at COMMIT
        REQUIRE(db.exec(R"(
            CREATE TABLE parent (id INTEGER PRIMARY KEY);
            CREATE TABLE child (parent INTEGER REFERENCES parent(id)
                                DEFERRABLE INITIALLY DEFERRED);
        )"));
        auto r = db.transaction([&]() -> result {
            REQUIRE(insert(1));
            REQUIRE(db.query("INSERT INTO child VALUES (?)", {99}));
            return {};
        });
        REQUIRE(!r);
        REQUIRE_THAT(r.error(),
                     Catch::Matchers::ContainsSubstring("FOREIGN KEY"));
        REQUIRE(count(db, "t") == 0);
        REQUIRE(count(db, "child") == 0);
    }
    SECTION("a transaction inside a transaction is an error") {
        auto r = db.transaction([&]() -> result {
            REQUIRE(insert(1));
            auto inner = db.transaction([&]() -> result { return {}; });
            REQUIRE(!inner);
            return {};
        });
        REQUIRE(r);
        REQUIRE(count(db, "t") == 1);
    }

    // after each case, no transaction is open
    REQUIRE(db.transaction([&]() -> result { return {}; }));
}
