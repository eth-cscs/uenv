// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/core.h>

#include <oci/digest.h>
#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/record_db.h>
#include <uenv/uenv.h>
#include <util/expected.h>
#include <util/sqlite.h>

namespace uenv {

namespace {

using util::unexpected;
using util::sqlite::database;
using util::sqlite::row;
using util::sqlite::value;

// The tables of the database. A blob is a TEXT digest, and a size is an
// INTEGER of bytes. The rows of layers are shared: a layer that is in two
// images, or that is also a layer on its own, has one row.
const std::vector<std::string> schema = {
    R"(CREATE TABLE images (
    digest      TEXT PRIMARY KEY,
    id          TEXT NOT NULL,
    added       TEXT NOT NULL,
    size        INTEGER NOT NULL,
    name        TEXT NOT NULL,
    version     TEXT NOT NULL,
    release     TEXT NOT NULL,
    description TEXT NOT NULL))",
    R"(CREATE TABLE image_meta (
    image TEXT NOT NULL REFERENCES images(digest) ON DELETE CASCADE,
    key   TEXT NOT NULL,
    value TEXT NOT NULL,
    PRIMARY KEY (image, key)))",
    R"(CREATE TABLE layers (
    digest        TEXT PRIMARY KEY,
    id            TEXT NOT NULL,
    squashfs      TEXT NOT NULL,
    squashfs_size INTEGER NOT NULL,
    name          TEXT NOT NULL,
    version       TEXT NOT NULL,
    release       TEXT NOT NULL,
    description   TEXT NOT NULL,
    mount         TEXT NOT NULL,
    relocatable   INTEGER NOT NULL))",
    R"(CREATE TABLE layer_meta (
    layer TEXT NOT NULL REFERENCES layers(digest) ON DELETE CASCADE,
    key   TEXT NOT NULL,
    value TEXT NOT NULL,
    PRIMARY KEY (layer, key)))",
    // position is the index of the layer in the index of the image: it is the
    // only record of the order of the layers of an overlay stack
    R"(CREATE TABLE image_layers (
    image    TEXT NOT NULL REFERENCES images(digest) ON DELETE CASCADE,
    position INTEGER NOT NULL,
    alias    TEXT NOT NULL,
    mount    TEXT NOT NULL,
    layer    TEXT NOT NULL REFERENCES layers(digest),
    PRIMARY KEY (image, position),
    UNIQUE (image, alias)))",
    R"(CREATE TABLE standalone_layers (
    layer TEXT PRIMARY KEY REFERENCES layers(digest),
    added TEXT NOT NULL,
    size  INTEGER NOT NULL))",
    // object is an image or a layer on its own
    R"(CREATE TABLE object_blobs (
    object TEXT NOT NULL,
    blob   TEXT NOT NULL,
    PRIMARY KEY (object, blob)))",
    "CREATE INDEX object_blobs_blob ON object_blobs(blob)",
};

//
// the values of a row
//

util::expected<oci::digest, std::string> digest_of_text(const std::string& s) {
    auto d = oci::digest::parse(s);
    if (!d) {
        return unexpected{fmt::format("'{}' is not a digest", s)};
    }
    return *d;
}

util::expected<oci::digest, std::string> digest_column(const row& r,
                                                       std::string_view col) {
    auto t = r.text(col);
    if (!t) {
        return unexpected{std::move(t.error())};
    }
    return digest_of_text(*t);
}

util::expected<uenv::name, std::string> name_column(const row& r,
                                                    std::string_view col) {
    auto t = r.text(col);
    if (!t) {
        return unexpected{std::move(t.error())};
    }
    auto n = uenv::name::parse(*t);
    if (!n) {
        return unexpected{fmt::format("the {} '{}' is not a name", col, *t)};
    }
    return *n;
}

util::expected<mount_point, std::string> mount_column(const row& r,
                                                      std::string_view col) {
    auto t = r.text(col);
    if (!t) {
        return unexpected{std::move(t.error())};
    }
    auto m = mount_point::parse(*t);
    if (!m) {
        return unexpected{
            fmt::format("the {} '{}' is not a mount point", col, *t)};
    }
    return *m;
}

util::expected<std::uint64_t, std::string> size_column(const row& r,
                                                       std::string_view col) {
    auto i = r.integer(col);
    if (!i) {
        return unexpected{std::move(i.error())};
    }
    if (*i < 0) {
        return unexpected{fmt::format("the {} {} is negative", col, *i)};
    }
    return static_cast<std::uint64_t>(*i);
}

util::expected<bool, std::string> bool_column(const row& r,
                                              std::string_view col) {
    auto i = r.integer(col);
    if (!i) {
        return unexpected{std::move(i.error())};
    }
    if (*i != 0 && *i != 1) {
        return unexpected{fmt::format("the {} {} is not 0 or 1", col, *i)};
    }
    return *i == 1;
}

util::expected<uenv_date, std::string> date_column(const row& r,
                                                   std::string_view col) {
    auto t = r.text(col);
    if (!t) {
        return unexpected{std::move(t.error())};
    }
    auto d = parse_uenv_date(*t);
    if (!d) {
        return unexpected{fmt::format("the {} '{}' is not a date: {}", col, *t,
                                      d.error().message())};
    }
    return *d;
}

std::string date_text(const uenv_date& d) {
    return fmt::format("{}", d);
}

// the label of a row of images or of layers, with the meta
util::expected<label_config, std::string>
label_of_row(const row& r, std::map<uenv::name, std::string> meta) {
    auto n = name_column(r, "name");
    if (!n) {
        return unexpected{std::move(n.error())};
    }
    auto version = name_column(r, "version");
    if (!version) {
        return unexpected{std::move(version.error())};
    }
    auto release = name_column(r, "release");
    if (!release) {
        return unexpected{std::move(release.error())};
    }
    auto description = r.text("description");
    if (!description) {
        return unexpected{std::move(description.error())};
    }
    return label_config{.name = std::move(*n),
                        .version = std::move(*version),
                        .release = std::move(*release),
                        .description = std::move(*description),
                        .meta = std::move(meta)};
}

// a stored label has a version and a release
util::expected<void, std::string> check_stored(const label_config& c,
                                               std::string_view what) {
    if (!c.version || !c.release) {
        return unexpected{fmt::format(
            "the {} {} can not be recorded: it has no version and release",
            what, c)};
    }
    return {};
}

//
// writes
//

util::expected<void, std::string> insert(database& db, const std::string& sql,
                                         const std::vector<value>& params) {
    auto r = db.query(sql, params);
    if (!r) {
        return unexpected{std::move(r.error())};
    }
    return {};
}

util::expected<void, std::string>
insert_meta(database& db, const std::string& table, const std::string& column,
            const oci::digest& d, const label_config& c) {
    for (const auto& [key, v] : c.meta) {
        if (auto r = insert(
                db,
                fmt::format("INSERT OR IGNORE INTO {} ({}, key, value) VALUES "
                            "(?, ?, ?)",
                            table, column),
                {d.string(), key.string(), v});
            !r) {
            return r;
        }
    }
    return {};
}

util::expected<void, std::string> insert_layer(database& db,
                                               const layer_record& l) {
    if (auto r = check_stored(l.label, "layer"); !r) {
        return r;
    }
    if (auto r = insert(
            db,
            "INSERT OR IGNORE INTO layers (digest, id, squashfs, "
            "squashfs_size, name, version, release, description, "
            "mount, relocatable) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            {l.digest.string(), oci_format::id_of(l.digest).string(),
             l.squashfs.string(), static_cast<std::int64_t>(l.squashfs_size),
             l.label.name.string(), l.label.version->string(),
             l.label.release->string(), l.label.description, l.mount.string(),
             std::int64_t{l.relocatable ? 1 : 0}});
        !r) {
        return r;
    }
    return insert_meta(db, "layer_meta", "layer", l.digest, l.label);
}

util::expected<void, std::string>
insert_blobs(database& db, const oci::digest& object,
             const std::vector<oci::digest>& blobs) {
    for (const auto& b : blobs) {
        if (auto r = insert(db,
                            "INSERT OR IGNORE INTO object_blobs (object, blob) "
                            "VALUES (?, ?)",
                            {object.string(), b.string()});
            !r) {
            return r;
        }
    }
    return {};
}

//
// reads
//

util::expected<std::vector<oci::digest>, std::string>
digests_of_rows(const std::vector<row>& rows, std::string_view col) {
    std::vector<oci::digest> out;
    for (const auto& r : rows) {
        auto d = digest_column(r, col);
        if (!d) {
            return unexpected{std::move(d.error())};
        }
        out.push_back(std::move(*d));
    }
    return out;
}

util::expected<std::map<uenv::name, std::string>, std::string>
read_meta(database& db, const std::string& table, const std::string& column,
          const oci::digest& d) {
    auto rows = db.query(
        fmt::format("SELECT key, value FROM {} WHERE {} = ?", table, column),
        {d.string()});
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    std::map<uenv::name, std::string> meta;
    for (const auto& r : *rows) {
        auto key = name_column(r, "key");
        if (!key) {
            return unexpected{std::move(key.error())};
        }
        auto v = r.text("value");
        if (!v) {
            return unexpected{std::move(v.error())};
        }
        meta.emplace(std::move(*key), std::move(*v));
    }
    return meta;
}

// a layer from a row with the columns of layers
util::expected<layer_record, std::string> layer_of_row(database& db,
                                                       const row& r) {
    auto digest = digest_column(r, "digest");
    if (!digest) {
        return unexpected{std::move(digest.error())};
    }
    auto meta = read_meta(db, "layer_meta", "layer", *digest);
    if (!meta) {
        return unexpected{std::move(meta.error())};
    }
    auto label = label_of_row(r, std::move(*meta));
    if (!label) {
        return unexpected{std::move(label.error())};
    }
    auto mount = mount_column(r, "mount");
    if (!mount) {
        return unexpected{std::move(mount.error())};
    }
    auto relocatable = bool_column(r, "relocatable");
    if (!relocatable) {
        return unexpected{std::move(relocatable.error())};
    }
    auto squashfs = digest_column(r, "squashfs");
    if (!squashfs) {
        return unexpected{std::move(squashfs.error())};
    }
    auto squashfs_size = size_column(r, "squashfs_size");
    if (!squashfs_size) {
        return unexpected{std::move(squashfs_size.error())};
    }
    return layer_record{.digest = std::move(*digest),
                        .label = std::move(*label),
                        .mount = std::move(*mount),
                        .relocatable = *relocatable,
                        .squashfs = std::move(*squashfs),
                        .squashfs_size = *squashfs_size};
}

util::expected<std::optional<layer_record>, std::string>
read_layer(database& db, const oci::digest& d) {
    auto rows = db.query("SELECT * FROM layers WHERE digest = ?", {d.string()});
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    if (rows->empty()) {
        return std::optional<layer_record>{};
    }
    auto l = layer_of_row(db, rows->front());
    if (!l) {
        return unexpected{std::move(l.error())};
    }
    return std::optional<layer_record>{std::move(*l)};
}

util::expected<std::optional<image_record>, std::string>
read_image(database& db, const oci::digest& d) {
    auto rows = db.query("SELECT * FROM images WHERE digest = ?", {d.string()});
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    if (rows->empty()) {
        return std::optional<image_record>{};
    }
    const auto& r = rows->front();
    auto meta = read_meta(db, "image_meta", "image", d);
    if (!meta) {
        return unexpected{std::move(meta.error())};
    }
    auto label = label_of_row(r, std::move(*meta));
    if (!label) {
        return unexpected{std::move(label.error())};
    }
    auto added = date_column(r, "added");
    if (!added) {
        return unexpected{std::move(added.error())};
    }
    auto size = size_column(r, "size");
    if (!size) {
        return unexpected{std::move(size.error())};
    }

    auto layer_rows =
        db.query("SELECT alias, mount, layer FROM image_layers WHERE image = ? "
                 "ORDER BY position",
                 {d.string()});
    if (!layer_rows) {
        return unexpected{std::move(layer_rows.error())};
    }
    std::vector<image_layer> layers;
    for (const auto& lr : *layer_rows) {
        auto alias = name_column(lr, "alias");
        if (!alias) {
            return unexpected{std::move(alias.error())};
        }
        auto mount = mount_column(lr, "mount");
        if (!mount) {
            return unexpected{std::move(mount.error())};
        }
        auto layer_digest = digest_column(lr, "layer");
        if (!layer_digest) {
            return unexpected{std::move(layer_digest.error())};
        }
        auto layer = read_layer(db, *layer_digest);
        if (!layer) {
            return unexpected{std::move(layer.error())};
        }
        // the foreign key of image_layers makes this impossible
        if (!*layer) {
            return unexpected{
                fmt::format("its layer {} has no record", *layer_digest)};
        }
        layers.push_back(image_layer{.alias = std::move(*alias),
                                     .mount = std::move(*mount),
                                     .layer = std::move(**layer)});
    }
    return std::optional<image_record>{
        image_record{.digest = d,
                     .label = std::move(*label),
                     .added = *added,
                     .size = *size,
                     .layers = std::move(layers)}};
}

util::expected<std::optional<standalone_layer>, std::string>
read_standalone(database& db, const oci::digest& d) {
    auto rows = db.query("SELECT added, size FROM standalone_layers WHERE "
                         "layer = ?",
                         {d.string()});
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    if (rows->empty()) {
        return std::optional<standalone_layer>{};
    }
    auto added = date_column(rows->front(), "added");
    if (!added) {
        return unexpected{std::move(added.error())};
    }
    auto size = size_column(rows->front(), "size");
    if (!size) {
        return unexpected{std::move(size.error())};
    }
    auto layer = read_layer(db, d);
    if (!layer) {
        return unexpected{std::move(layer.error())};
    }
    // the foreign key of standalone_layers makes this impossible
    if (!*layer) {
        return unexpected{std::string{"it has no layer record"}};
    }
    return std::optional<standalone_layer>{standalone_layer{
        .layer = std::move(**layer), .added = *added, .size = *size}};
}

// The digests of the records in the table `from`, whose rows are o, that
// match q. meta_table and meta_column name the meta of the records.
util::expected<std::vector<oci::digest>, std::string>
matching_digests(database& db, const std::string& from,
                 const std::string& meta_table, const std::string& meta_column,
                 const record_query& q) {
    std::string sql =
        fmt::format("SELECT o.digest AS digest FROM {} WHERE 1", from);
    std::vector<value> params;
    auto match = [&](const char* column, const std::optional<uenv::name>& v) {
        if (v) {
            sql += fmt::format(" AND o.{} = ?", column);
            params.push_back(v->string());
        }
    };
    match("name", q.name);
    match("version", q.version);
    match("release", q.release);
    for (const auto& [key, v] : q.meta) {
        // a record that does not have the key matches each value
        sql += fmt::format(
            " AND (NOT EXISTS (SELECT 1 FROM {0} m WHERE m.{1} = o.digest AND "
            "m.key = ?) OR EXISTS (SELECT 1 FROM {0} m WHERE m.{1} = o.digest "
            "AND m.key = ? AND m.value = ?))",
            meta_table, meta_column);
        params.push_back(key.string());
        params.push_back(key.string());
        params.push_back(v);
    }
    if (q.id) {
        if (const auto* d = std::get_if<oci::digest>(&*q.id)) {
            sql += " AND o.digest = ?";
            params.push_back(d->string());
        } else {
            sql += " AND o.id = ?";
            params.push_back(std::get<util::uenv_id>(*q.id).string());
        }
    }
    sql += " ORDER BY o.name, o.version, o.release, o.digest";
    auto rows = db.query(sql, params);
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    return digests_of_rows(*rows, "digest");
}

// Create the tables of a new database and set its layout version, in a
// transaction. Two processes can create the database at the same time: the
// version is read again in the transaction, which holds the write lock, and a
// database that has a version is not changed.
util::expected<void, std::string> create_schema(database& db) {
    return db.transaction([&db]() -> util::expected<void, std::string> {
        auto v = db.user_version();
        if (!v) {
            return unexpected{std::move(v.error())};
        }
        if (*v != 0) {
            return {};
        }
        for (const auto& statement : schema) {
            if (auto e = db.exec(statement); !e) {
                return e;
            }
        }
        return db.set_user_version(record_db::layout_version);
    });
}

// The records with the digests, or the first error. read gives the record of
// one digest, or nothing if it has none.
template <typename Record, typename Read>
util::expected<std::vector<Record>, std::string> read_records(
    const std::string& name,
    const util::expected<std::vector<oci::digest>, std::string>& digests,
    Read&& read) {
    if (!digests) {
        return unexpected{
            fmt::format("the database {}: {}", name, digests.error())};
    }
    std::vector<Record> out;
    for (const auto& d : *digests) {
        auto r = read(d);
        if (!r) {
            return unexpected{
                fmt::format("the database {} has an invalid record of {}: {}",
                            name, d, r.error())};
        }
        if (*r) {
            out.push_back(std::move(**r));
        }
    }
    return out;
}

} // namespace

record_db::record_db(util::sqlite::database db, std::string name)
    : db_(std::move(db)), name_(std::move(name)) {
}

util::expected<record_db, std::string>
record_db::open(const std::filesystem::path& path,
                util::sqlite::open_mode mode) {
    auto db = database::open(path, mode);
    if (!db) {
        return unexpected{std::move(db.error())};
    }
    record_db result{std::move(*db), path.string()};
    auto& d = result.db_;
    if (mode == util::sqlite::open_mode::create) {
        if (auto r = create_schema(d); !r) {
            return unexpected{
                fmt::format("unable to create the database {}: {}",
                            path.string(), r.error())};
        }
    }
    auto version = d.user_version();
    if (!version) {
        return unexpected{std::move(version.error())};
    }
    if (*version != layout_version) {
        return unexpected{fmt::format(
            "the database {} has the layout version {}, and this version of "
            "uenv reads only version {}",
            path.string(), *version, layout_version)};
    }
    return result;
}

util::expected<record_db, std::string> record_db::memory() {
    auto db = database::open_memory();
    if (!db) {
        return unexpected{std::move(db.error())};
    }
    record_db result{std::move(*db), ":memory:"};
    if (auto r = create_schema(result.db_); !r) {
        return unexpected{std::move(r.error())};
    }
    return result;
}

util::expected<void, std::string>
record_db::add(const image_record& r, const std::vector<oci::digest>& blobs) {
    if (auto c = check_stored(r.label, "image"); !c) {
        return c;
    }
    return db_.transaction([&]() -> util::expected<void, std::string> {
        const auto d = r.digest.string();
        if (auto q = insert(
                db_,
                "INSERT OR IGNORE INTO images (digest, id, added, size, name, "
                "version, release, description) VALUES (?, ?, ?, ?, ?, ?, ?, "
                "?)",
                {d, oci_format::id_of(r.digest).string(), date_text(r.added),
                 static_cast<std::int64_t>(r.size), r.label.name.string(),
                 r.label.version->string(), r.label.release->string(),
                 r.label.description});
            !q) {
            return q;
        }
        if (auto q = insert_meta(db_, "image_meta", "image", r.digest, r.label);
            !q) {
            return q;
        }
        for (std::size_t i = 0; i < r.layers.size(); ++i) {
            const auto& l = r.layers[i];
            if (auto q = insert_layer(db_, l.layer); !q) {
                return q;
            }
            if (auto q =
                    insert(db_,
                           "INSERT OR IGNORE INTO image_layers (image, "
                           "position, alias, mount, layer) VALUES (?, ?, "
                           "?, ?, ?)",
                           {d, static_cast<std::int64_t>(i), l.alias.string(),
                            l.mount.string(), l.layer.digest.string()});
                !q) {
                return q;
            }
        }
        return insert_blobs(db_, r.digest, blobs);
    });
}

util::expected<void, std::string>
record_db::add(const standalone_layer& r,
               const std::vector<oci::digest>& blobs) {
    return db_.transaction([&]() -> util::expected<void, std::string> {
        if (auto q = insert_layer(db_, r.layer); !q) {
            return q;
        }
        if (auto q = insert(db_,
                            "INSERT OR IGNORE INTO standalone_layers (layer, "
                            "added, size) VALUES (?, ?, ?)",
                            {r.layer.digest.string(), date_text(r.added),
                             static_cast<std::int64_t>(r.size)});
            !q) {
            return q;
        }
        return insert_blobs(db_, r.layer.digest, blobs);
    });
}

util::expected<std::vector<oci::digest>, std::string>
record_db::remove(const oci::digest& d) {
    std::vector<oci::digest> released;
    auto result = db_.transaction([&]() -> util::expected<void, std::string> {
        const auto ds = d.string();
        auto found = db_.query(
            "SELECT 1 FROM images WHERE digest = ? UNION ALL SELECT 1 FROM "
            "standalone_layers WHERE layer = ?",
            {ds, ds});
        if (!found) {
            return unexpected{std::move(found.error())};
        }
        if (found->empty()) {
            return unexpected{fmt::format(
                "{} is not an image or a layer on its own in the database {}",
                d, name_)};
        }
        auto rows = db_.query(
            "SELECT blob FROM object_blobs WHERE object = ? ORDER BY blob",
            {ds});
        if (!rows) {
            return unexpected{std::move(rows.error())};
        }
        auto blobs = digests_of_rows(*rows, "blob");
        if (!blobs) {
            return unexpected{
                fmt::format("the database {}: {}", name_, blobs.error())};
        }
        // the meta and the layers of an image go with it (ON DELETE CASCADE)
        for (const auto* sql : {"DELETE FROM images WHERE digest = ?",
                                "DELETE FROM standalone_layers WHERE layer = ?",
                                "DELETE FROM object_blobs WHERE object = ?"}) {
            if (auto q = insert(db_, sql, {ds}); !q) {
                return q;
            }
        }
        // the layers that no image and no layer on its own uses
        if (auto q = db_.exec(
                "DELETE FROM layers WHERE digest NOT IN (SELECT layer FROM "
                "image_layers) AND digest NOT IN (SELECT layer FROM "
                "standalone_layers)");
            !q) {
            return q;
        }
        for (const auto& b : *blobs) {
            auto used =
                db_.query("SELECT 1 FROM object_blobs WHERE blob = ? LIMIT 1",
                          {b.string()});
            if (!used) {
                return unexpected{std::move(used.error())};
            }
            if (used->empty()) {
                released.push_back(b);
            }
        }
        return {};
    });
    if (!result) {
        return unexpected{std::move(result.error())};
    }
    return released;
}

util::expected<std::vector<image_record>, std::string>
record_db::images(const record_query& q) {
    return read_records<image_record>(
        name_, matching_digests(db_, "images o", "image_meta", "image", q),
        [this](const oci::digest& d) { return read_image(db_, d); });
}

util::expected<std::vector<layer_record>, std::string>
record_db::layers(const record_query& q) {
    return read_records<layer_record>(
        name_, matching_digests(db_, "layers o", "layer_meta", "layer", q),
        [this](const oci::digest& d) { return read_layer(db_, d); });
}

util::expected<std::vector<standalone_layer>, std::string>
record_db::standalone_layers(const record_query& q) {
    return read_records<standalone_layer>(
        name_,
        matching_digests(
            db_, "layers o JOIN standalone_layers s ON s.layer = o.digest",
            "layer_meta", "layer", q),
        [this](const oci::digest& d) { return read_standalone(db_, d); });
}

util::expected<std::vector<image_record>, std::string>
record_db::images_with_layer(const oci::digest& d) {
    auto rows = db_.query(
        "SELECT DISTINCT i.digest AS digest FROM images i JOIN image_layers il "
        "ON il.image = i.digest WHERE il.layer = ? ORDER BY i.name, "
        "i.version, i.release, i.digest",
        {d.string()});
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    return read_records<image_record>(
        name_, digests_of_rows(*rows, "digest"),
        [this](const oci::digest& image) { return read_image(db_, image); });
}

util::expected<std::vector<oci::digest>, std::string>
record_db::blobs_of(const oci::digest& d) {
    auto rows = db_.query(
        "SELECT blob FROM object_blobs WHERE object = ? ORDER BY blob",
        {d.string()});
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    auto blobs = digests_of_rows(*rows, "blob");
    if (!blobs) {
        return unexpected{
            fmt::format("the database {}: {}", name_, blobs.error())};
    }
    return blobs;
}

util::expected<std::vector<oci::digest>, std::string> record_db::all_blobs() {
    auto rows =
        db_.query("SELECT DISTINCT blob FROM object_blobs ORDER BY blob");
    if (!rows) {
        return unexpected{std::move(rows.error())};
    }
    auto blobs = digests_of_rows(*rows, "blob");
    if (!blobs) {
        return unexpected{
            fmt::format("the database {}: {}", name_, blobs.error())};
    }
    return blobs;
}

} // namespace uenv
