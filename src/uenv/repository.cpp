// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <set>
#include <vector>

#include <uenv/parse.h>
#include <uenv/repository.h>
#include <uenv/uenv.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/lustre.h>
#include <util/sha.h>
#include <util/sqlite.h>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

namespace fs = std::filesystem;

//
// The repository of uenv v1: the database index.db at the root of a
// repository, and the images in images/<sha>/. Only the update of a
// repository to v2 (repo_update_v2) needs it after the commands move to the
// store. Remove this file with the v1 support.
//

namespace uenv::v1 {

template <typename T> using hopefully = util::expected<T, std::string>;

using util::unexpected;

std::vector<std::string> schema_tables();

namespace {

using util::sqlite::database;

// Create the tables of a new repository, in one transaction.
hopefully<void> create_schema(database& db) {
    return db.transaction([&db]() -> hopefully<void> {
        for (const auto& table : schema_tables()) {
            if (auto r = db.exec(table); !r) {
                return r;
            }
        }
        return {};
    });
}

// Make a record from a row of the records view.
hopefully<uenv_record> record_from_row(const util::sqlite::row& row) {
    const auto system = row.text("system");
    const auto uarch = row.text("uarch");
    const auto name = row.text("name");
    const auto version = row.text("version");
    const auto tag = row.text("tag");
    const auto date_text = row.text("date");
    const auto sha_text = row.text("sha256");
    const auto id_text = row.text("id");
    for (const auto* column : {&system, &uarch, &name, &version, &tag,
                               &date_text, &sha_text, &id_text}) {
        if (!*column) {
            return unexpected(column->error());
        }
    }
    const auto size = row.integer("size");
    if (!size) {
        return unexpected(size.error());
    }
    if (*size < 0) {
        return unexpected(fmt::format("invalid size in database: {}", *size));
    }

    auto date = parse_uenv_date(*date_text);
    if (!date) {
        return unexpected(
            fmt::format("invalid date {}", date.error().message()));
    }
    auto sha = sha256::parse(*sha_text);
    if (!sha) {
        return unexpected(fmt::format("invalid sha256 in database: {}",
                                      sha.error().message()));
    }
    auto id = uenv_id::parse(*id_text);
    if (!id) {
        return unexpected(
            fmt::format("invalid id in database: {}", id.error().message()));
    }
    return uenv_record{*system,
                       *uarch,
                       *name,
                       *version,
                       *tag,
                       *date,
                       static_cast<std::size_t>(*size),
                       *sha,
                       *id};
}

} // namespace

struct repository_impl {
    repository_impl(database db, std::optional<fs::path> path,
                    bool readonly = true)
        : db(std::move(db)), path(std::move(path)), is_readonly(readonly) {
    }
    repository_impl(repository_impl&&) = default;
    mutable database db;
    std::optional<fs::path> path;

    util::expected<std::vector<uenv_record>, std::string>
    query(const uenv_label&, bool partial_name = false) const;
    repository::pathset uenv_paths(sha256) const;

    bool contains(const uenv_record&) const;

    util::expected<void, std::string> add(const uenv_record&);
    util::expected<record_set, std::string> remove(const uenv_record&);
    util::expected<record_set, std::string> remove(const sha256&);

    const bool is_readonly;
};

repository::repository(repository&&) = default;
repository::repository(std::unique_ptr<repository_impl> impl)
    : impl_(std::move(impl)) {
}

repo_state validate_repository(const fs::path& repo_path) {
    using enum repo_state;

    if (!util::path_is_dir(repo_path)) {
        spdlog::debug("validate_repository: repository path {} does not exist",
                      repo_path);
        return no_exist;
    }
    spdlog::debug("validate_repository: repository path {} exists", repo_path);

    auto db_path = repo_path / "index.db";
    if (!util::path_is_file(db_path)) {
        spdlog::debug("validate_repository: database {} does not exist",
                      db_path);
        // the path exists, but there is no database file
        return no_exist;
    }
    spdlog::debug("validate_repository: database {} exists", db_path);

    const auto level = std::min(util::file_access_level(repo_path),
                                util::file_access_level(db_path));
    spdlog::debug("validate_repository: status {}",
                  (level == util::file_level::none
                       ? "invalid"
                       : (level == util::file_level::readonly ? "read-only"
                                                              : "read-write")));
    switch (level) {
    case util::file_level::none:
        return invalid;
    case util::file_level::readonly:
        return readonly;
    case util::file_level::readwrite:
        return readwrite;
    }

    // all cases should be handled above
    return invalid;
}

util::expected<repository, std::string>
open_repository(const fs::path& repo_path, repo_open_mode mode) {
    using enum repo_open_mode;
    const auto initial_state = validate_repository(repo_path);

    switch (initial_state) {
    case repo_state::invalid:
        return unexpected(
            fmt::format("the repository {} is invalid", repo_path));
    case repo_state::no_exist:
        return unexpected(
            fmt::format("the repository {} does not exist", repo_path));
    case repo_state::readonly:
        if (mode == readwrite) {
            return unexpected(
                fmt::format("the repository {} is read only", repo_path));
        }
    default:
        break;
    }

    // open the sqlite database
    auto db_path = repo_path / "index.db";
    auto db = database::open(db_path, mode == readwrite
                                          ? util::sqlite::open_mode::readwrite
                                          : util::sqlite::open_mode::readonly);
    if (!db) {
        return unexpected(db.error());
    }

    return repository(std::make_unique<repository_impl>(
        std::move(*db), repo_path,
        mode != readwrite // whether the repository is readonly
        ));
}

// creates a new repository at the location repo_path, and returns a writeable
// repositry type that refers to the new repository..
// by default exists_okay=false: if a repository exists at repo_path, it is
// treated as an error.
// if exists_okay, and the repository exists with write access, return a
// reference to the existing repository.
util::expected<repository, std::string>
create_repository(const fs::path& repo_path, repo_create_mode mode) {
    using enum repo_state;
    using enum repo_create_mode;

    const auto abs = util::absolute_path(repo_path);
    if (!abs) {
        return unexpected(abs.error());
    }
    const auto abs_repo_path = *abs;

    const auto initial_state = validate_repository(abs_repo_path);
    switch (initial_state) {
    case invalid:
        return unexpected(fmt::format(
            "unable to create repository: {} is invalid", abs_repo_path));
    case readonly:
        return unexpected(fmt::format(
            "unable to create repository: {} already exists and is read only",
            abs_repo_path));
    case readwrite:
        if (mode == create) {
            return unexpected(
                fmt::format("unable to create repository: {} already exists",
                            abs_repo_path));
        } else {
            return open_repository(repo_path, repo_open_mode::readwrite);
        }
        break;
    default:
        break;
    }

    spdlog::debug("creating repo path {}", abs_repo_path);
    {
        std::error_code ec;
        fs::create_directories(abs_repo_path, ec);
        if (ec) {
            spdlog::error("unable to create repository path: {}", ec.message());
            return unexpected("unable to create repository");
        }
    }

    // apply lustre striping to repository
    if (lustre::is_lustre(abs_repo_path)) {
        if (auto p = lustre::load_path(abs_repo_path, {})) {
            if (!lustre::is_striped(*p)) {
                lustre::set_striping(*p, lustre::default_striping);
            }
        }
    }

    auto db_path = abs_repo_path / "index.db";

    // create the sqlite database: it is an error if one is already there
    if (util::path_exists(db_path)) {
        spdlog::error("unable to create repository database: {} already exists",
                      db_path);
        return unexpected("unable to create repository");
    }
    auto db = database::open(db_path, util::sqlite::open_mode::create);
    if (!db) {
        spdlog::error("unable to create repository database: {}", db.error());
        return unexpected("unable to create repository");
    }
    if (auto r = create_schema(*db); !r) {
        spdlog::error(r.error());
        return unexpected("unable to create repository");
    }

    return repository(
        std::make_unique<repository_impl>(std::move(*db), abs_repo_path, true));
}

util::expected<repository, std::string> create_repository() {
    auto db = database::open_memory();
    if (!db) {
        spdlog::error("unable to create repository database: {}", db.error());
        return unexpected("unable to create repository");
    }
    if (auto r = create_schema(*db); !r) {
        spdlog::error(r.error());
        return unexpected("unable to create repository");
    }

    return repository(
        std::make_unique<repository_impl>(std::move(*db), std::nullopt, true));
}

repository::pathset repository_impl::uenv_paths(sha256 sha) const {
    namespace fs = std::filesystem;

    const auto lit = sha.string();

    const fs::path repo_root = path ? *path : fs::path(".");
    const fs::path repo_store_root = repo_root / "images";

    return {.root = repo_root,
            .store_root = repo_store_root,
            .store = repo_store_root / lit,
            .meta = repo_store_root / lit / "meta",
            .squashfs = repo_store_root / lit / "store.squashfs",
            .manifest = repo_store_root / lit / "manifest.json"};
}

util::expected<void, std::string>
repository_impl::add(const uenv::uenv_record& r) {
    // the text of each value is the text that the records view returns
    const std::string sha = fmt::format("{}", r.sha);
    const std::string id = fmt::format("{}", r.id);
    const std::string date = fmt::format("{}", r.date);
    const auto size = static_cast<std::int64_t>(r.size_byte);

    auto body = [&]() -> hopefully<void> {
        if (auto q = db.query("INSERT OR IGNORE INTO images (sha256, id, "
                              "date, size) VALUES (?, ?, ?, ?)",
                              {sha, id, date, size});
            !q) {
            return unexpected(q.error());
        }
        if (auto q = db.query("INSERT OR IGNORE INTO uenv (system, uarch, "
                              "name, version) VALUES (?, ?, ?, ?)",
                              {r.system, r.uarch, r.name, r.version});
            !q) {
            return unexpected(q.error());
        }

        // The version_id of system/uarch/name/version, whether or not the
        // last INSERT added a row.
        auto ids = db.query("SELECT version_id FROM uenv WHERE system = ? AND "
                            "uarch = ? AND name = ? AND version = ?",
                            {r.system, r.uarch, r.name, r.version});
        if (!ids) {
            return unexpected(ids.error());
        }
        if (ids->size() != 1u) {
            return unexpected(
                fmt::format("{} rows in uenv for {}/{}@{}%{}, expected 1",
                            ids->size(), r.name, r.version, r.system, r.uarch));
        }
        auto version_id = ids->front().integer("version_id");
        if (!version_id) {
            return unexpected(version_id.error());
        }

        auto tags =
            db.query("SELECT tag FROM tags WHERE version_id = ? AND tag = ?",
                     {*version_id, r.tag});
        if (!tags) {
            return unexpected(tags.error());
        }

        auto q = tags->empty()
                     ? db.query("INSERT INTO tags (version_id, tag, sha256) "
                                "VALUES (?, ?, ?)",
                                {*version_id, r.tag, sha})
                     : db.query("UPDATE tags SET sha256 = ? WHERE "
                                "version_id = ? AND tag = ?",
                                {sha, *version_id, r.tag});
        if (!q) {
            return unexpected(q.error());
        }
        return {};
    };

    if (auto t = db.transaction(body); !t) {
        spdlog::error("repository_impl::add: {}", t.error());
        return unexpected("unable to update database");
    }
    return {};
}

util::expected<record_set, std::string>
repository_impl::remove(const sha256& sha) {
    std::vector<uenv_record> matches;
    auto body = [&]() -> hopefully<void> {
        auto m = query(uenv_label{.name = sha.string()});
        if (!m) {
            return unexpected(m.error());
        }
        matches = std::move(*m);
        if (auto q =
                db.query("DELETE FROM images WHERE sha256 = ?", {sha.string()});
            !q) {
            return unexpected(q.error());
        }
        return {};
    };

    if (auto t = db.transaction(body); !t) {
        spdlog::error("repository_impl::remove: {}", t.error());
        return unexpected("unable to update database");
    }
    return matches;
}

bool repository_impl::contains(const uenv_record& record) const {
    auto matches = query({.name = record.name,
                          .version = record.version,
                          .tag = record.tag,
                          .system = record.system,
                          .uarch = record.uarch});
    if (!matches) {
        spdlog::error("repository_impl::contains: {}", matches.error());
        return false;
    }
    return !matches->empty();
}

util::expected<record_set, std::string>
repository_impl::remove(const uenv_record& record) {
    std::vector<uenv_record> matches;
    auto body = [&]() -> hopefully<void> {
        auto m = query({.name = record.name,
                        .version = record.version,
                        .tag = record.tag,
                        .system = record.system,
                        .uarch = record.uarch});
        if (!m) {
            return unexpected(m.error());
        }
        matches = std::move(*m);
        if (matches.empty()) {
            return {};
        }
        if (auto q = db.query(R"(
DELETE FROM tags
WHERE sha256 = ? AND tag = ? AND version_id IN (
    SELECT version_id FROM uenv
    WHERE system = ? AND uarch = ? AND name = ? AND version = ?)
)",
                              {fmt::format("{}", record.sha), record.tag,
                               record.system, record.uarch, record.name,
                               record.version});
            !q) {
            return unexpected(q.error());
        }
        return {};
    };

    if (auto t = db.transaction(body); !t) {
        spdlog::error("repository_impl::remove: {}", t.error());
        return unexpected("unable to update database");
    }
    return matches;
}

util::expected<std::vector<uenv_record>, std::string>
repository_impl::query(const uenv_label& label, bool partial_name) const {
    std::vector<uenv_record> results;

    // the terms of the WHERE clause, and the value bound to each
    std::vector<std::string> terms;
    std::vector<util::sqlite::value> params;
    auto add_term = [&terms, &params](std::string term, std::string value) {
        terms.push_back(std::move(term));
        params.emplace_back(std::move(value));
    };
    if (label.name) {
        add_term(partial_name ? "name LIKE ? || '%'" : "name = ?", *label.name);
    }
    if (label.tag) {
        add_term("tag = ?", *label.tag);
    }
    if (label.version) {
        add_term("version = ?", *label.version);
    }
    if (label.uarch) {
        add_term("uarch = ?", *label.uarch);
    }
    if (label.system) {
        add_term("system = ?", *label.system);
    }

    // add the records that match the terms to results
    auto select = [&]() -> hopefully<void> {
        const std::string sql =
            terms.empty() ? "SELECT * FROM records"
                          : fmt::format("SELECT * FROM records WHERE {}",
                                        fmt::join(terms, " AND "));
        auto rows = db.query(sql, params);
        if (!rows) {
            return unexpected(
                fmt::format("creating database query: {}", rows.error()));
        }
        for (const auto& row : *rows) {
            auto record = record_from_row(row);
            if (!record) {
                return unexpected(record.error());
            }
            results.push_back(std::move(*record));
        }
        return {};
    };

    if (auto r = select(); !r) {
        return unexpected(r.error());
    }

    // A name on its own could also be an id or a sha256: search for those
    // in place of the name.
    if (label.only_name()) {
        terms.erase(terms.begin());
        params.erase(params.begin());
        if (auto id = uenv_id::parse(*label.name)) {
            add_term("id = ?", id->string());
            if (auto r = select(); !r) {
                return unexpected(r.error());
            }
        } else if (auto sha = sha256::parse(*label.name)) {
            add_term("sha256 = ?", sha->string());
            if (auto r = select(); !r) {
                return unexpected(r.error());
            }
        }
    }

    // sort the results
    std::sort(results.begin(), results.end());
    // remove duplicates
    results.erase(std::unique(results.begin(), results.end()), results.end());

    return results;
}

// schema

std::vector<std::string> schema_tables() {
    return {
        R"(CREATE TABLE images (
            sha256 TEXT PRIMARY KEY CHECK(length(sha256)==64),
            id TEXT UNIQUE CHECK(length(id)==16),
            date TEXT NOT NULL,
            size INTEGER NOT NULL);
        )",
        R"(CREATE TABLE uenv (
            version_id INTEGER PRIMARY KEY,
            system TEXT NOT NULL,
            uarch TEXT NOT NULL,
            name TEXT NOT NULL,
            version TEXT NOT NULL,
            UNIQUE (system, uarch, name, version));
        )",
        R"(CREATE TABLE tags (
            version_id INTEGER,
            tag TEXT NOT NULL,
            sha256 TEXT NOT NULL,
            PRIMARY KEY (version_id, tag),
            FOREIGN KEY (version_id)
                REFERENCES uenv (version_id)
                    ON DELETE CASCADE
                    ON UPDATE CASCADE,
            FOREIGN KEY (sha256)
                REFERENCES images (sha256)
                    ON DELETE CASCADE
                    ON UPDATE CASCADE);
        )",
        R"(CREATE VIEW records AS
            SELECT
                uenv.system  AS system,
                uenv.uarch   AS uarch,
                uenv.name      AS name,
                uenv.version   AS version,
                tags.tag       AS tag,
                images.date    AS date,
                images.size    AS size,
                tags.sha256    AS sha256,
                images.id      AS id
            FROM tags
                INNER JOIN uenv   ON uenv.version_id = tags.version_id
                INNER JOIN images ON images.sha256   = tags.sha256;
        )",
        R"(CREATE TRIGGER delete_orphan_uenv
            AFTER DELETE ON tags
            FOR EACH ROW
            BEGIN
                DELETE FROM uenv
                WHERE version_id NOT IN (SELECT DISTINCT version_id FROM tags);
            END;
        )",
        R"(CREATE TRIGGER delete_orphan_image
            AFTER DELETE ON tags
            FOR EACH ROW
            BEGIN
                DELETE FROM images
                WHERE sha256 NOT IN (SELECT DISTINCT sha256 FROM tags);
            END;
        )",
    };
}

bool record_set::empty() const {
    return records_.empty();
}
std::size_t record_set::size() const {
    return records_.size();
}

bool record_set::unique_sha() const {
    if (empty()) {
        return false;
    }
    if (size() == 1u) {
        return true;
    }
    auto sha = records_.front().sha;
    for (auto& r : records_) {
        if (r.sha != sha) {
            return false;
        }
    }
    return true;
};

record_set::iterator record_set::begin() {
    return records_.begin();
}
record_set::iterator record_set::end() {
    return records_.end();
}
record_set::const_iterator record_set::begin() const {
    return records_.begin();
}
record_set::const_iterator record_set::end() const {
    return records_.end();
}
record_set::const_iterator record_set::cbegin() const {
    return records_.cbegin();
}
record_set::const_iterator record_set::cend() const {
    return records_.cend();
}

// wrapping the pimpled implementation

repository::~repository() = default;

std::optional<fs::path> repository::path() const {
    return impl_->path;
}

util::expected<record_set, std::string>
repository::query(const uenv_label& label, bool partial_name) const {
    return impl_->query(label, partial_name);
}

util::expected<void, std::string> repository::add(const uenv_record& r) {
    return impl_->add(r);
}

util::expected<record_set, std::string>
repository::remove(const uenv_record& r) {
    return impl_->remove(r);
}

util::expected<record_set, std::string> repository::remove(const sha256& r) {
    return impl_->remove(r);
}

bool repository::is_in_memory() const {
    // the repository is in memory if the path is not set
    return !(impl_->path.has_value());
}

bool repository::is_readonly() const {
    return impl_->is_readonly;
}

repository::pathset repository::uenv_paths(sha256 sha) const {
    return impl_->uenv_paths(sha);
}

bool repository::contains(const uenv_record& r) const {
    return impl_->contains(r);
}

} // namespace uenv::v1

namespace uenv {

uenv_label apply_system(uenv_label label,
                        std::optional<std::string> system_name) {
    // convert the star wildcard into nullopt
    if (system_name && system_name.value() == "*") {
        system_name = std::nullopt;
    }

    if (!label.system) {
        label.system = system_name;
    } else if (label.system.value() == "*") {
        label.system = std::nullopt;
    }
    return label;
}

uenv_description apply_system(uenv_description desc,
                              std::optional<std::string> system_name) {
    if (auto l = desc.label()) {
        auto nl = apply_system(l.value(), system_name);
        if (desc.mount()) {
            return uenv_description{nl, desc.mount().value()};
        }
        return uenv_description{nl};
    }
    return desc;
}

} // namespace uenv
