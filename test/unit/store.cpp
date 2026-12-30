// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <sys/stat.h>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <uenv/store.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/sqlite.h>

#include "model_fixtures.h"
#include "store_fixtures.h"

using fixtures::mp;
using fixtures::n;
using fixtures::put_image;
using fixtures::put_layer;
using fixtures::write;
using uenv::store;
using mode = util::sqlite::open_mode;
namespace fs = std::filesystem;
namespace of = uenv::oci_format;

namespace {

std::vector<std::string> files_in(const fs::path& dir) {
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(dir)) {
        out.push_back(e.path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

TEST_CASE("store: create and open", "[store]") {
    const auto root = util::make_temp_dir().value() / "repo";
    {
        auto s = store::create(root);
        REQUIRE(s);
        REQUIRE(s->root() == root);
    }
    REQUIRE(files_in(root / "v2") ==
            std::vector<std::string>{"blobs", "index.db", "index.json",
                                     "oci-layout", "tmp"});
    REQUIRE(util::read_file(root / "v2" / "oci-layout").value() ==
            R"({"imageLayoutVersion":"1.0.0"})");
    const auto index =
        oci::parse_index(util::read_file(root / "v2" / "index.json").value());
    REQUIRE(index);
    REQUIRE(index->manifests.empty());
    REQUIRE(files_in(root / "v2" / "tmp").empty());

    // create opens a repository that exists, and changes nothing
    write(root / "v2" / "oci-layout", "unchanged");
    REQUIRE(store::create(root));
    REQUIRE(util::read_file(root / "v2" / "oci-layout").value() == "unchanged");
    REQUIRE(store::open(root, mode::readonly));
    REQUIRE(store::open(root, mode::readwrite));
    auto c = store::open(root, mode::create);
    REQUIRE_FALSE(c);
    REQUIRE(c.error() == fmt::format("the repository {} can not be created "
                                     "by open",
                                     root.string()));

    // a create that stopped before the database is completed
    const auto partial = util::make_temp_dir().value() / "partial";
    fs::create_directories(partial / "v2" / "tmp");
    REQUIRE_FALSE(store::open(partial, mode::readwrite));
    REQUIRE(store::create(partial));
    REQUIRE(store::open(partial, mode::readwrite));
}

TEST_CASE("store: what is not a v2 repository", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto error = [](util::expected<store, std::string> r) {
        REQUIRE_FALSE(r);
        return r.error();
    };

    // nothing
    REQUIRE(
        error(store::open(dir / "none", mode::readonly)) ==
        fmt::format("there is no repository at {}", (dir / "none").string()));
    REQUIRE(error(store::open(dir, mode::readonly)) ==
            fmt::format("there is no repository at {}", dir.string()));

    // a file
    write(dir / "file", "x");
    const auto not_repo =
        fmt::format("{} is not a repository", (dir / "file").string());
    REQUIRE(error(store::open(dir / "file", mode::readonly)) == not_repo);
    REQUIRE(error(store::create(dir / "file")) == not_repo);

    // a v1 repository: it is converted by the migration, not here
    fs::create_directories(dir / "v1");
    write(dir / "v1" / "index.db", "");
    const auto v1 = fmt::format(
        "the repository {0} is out of date: update it with `uenv repo update "
        "{0}`",
        (dir / "v1").string());
    REQUIRE(error(store::open(dir / "v1", mode::readwrite)) == v1);
    REQUIRE(error(store::create(dir / "v1")) == v1);
    REQUIRE_FALSE(fs::exists(dir / "v1" / "v2"));
}

TEST_CASE("store: put_bytes and read_blob", "[store]") {
    const auto root = util::make_temp_dir().value();
    auto s = store::create(root).value();
    const auto b = oci::blob::make(std::string_view{"some bytes"});
    REQUIRE_FALSE(s.has_blob(b.digest()));
    REQUIRE_FALSE(s.blob_file(b.digest()));
    REQUIRE(s.put_bytes(b));
    REQUIRE(s.has_blob(b.digest()));
    // the place of a blob in the OCI image layout
    REQUIRE(s.blob_file(b.digest()) ==
            root / "v2" / "blobs" / "sha256" / b.digest().hex());
    REQUIRE(s.read_blob(b.digest()).value() == "some bytes");
    REQUIRE(files_in(root / "v2" / "tmp").empty());

    // a blob that is in the store is not written again, and it is made new
    const auto path = s.blob_file(b.digest()).value();
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(48);
    fs::last_write_time(path, old);
    REQUIRE(s.put_bytes(b));
    REQUIRE(fs::last_write_time(path) > old + std::chrono::hours(47));

    // what read_blob refuses
    const auto other = oci::blob::make(std::string_view{"other"});
    auto r = s.read_blob(other.digest());
    REQUIRE_FALSE(r);
    REQUIRE(r.error() ==
            fmt::format("the blob {} is not in the store", other.digest()));
    // a blob that was changed
    write(path, "changed");
    r = s.read_blob(b.digest());
    REQUIRE_FALSE(r);
    REQUIRE(r.error() == fmt::format("the blob {} in the store does not have "
                                     "its digest",
                                     b.digest()));
    // too large to read
    write(path, std::string(store::max_read_size + 1, 'x'));
    r = s.read_blob(b.digest());
    REQUIRE_FALSE(r);
    REQUIRE(r.error().starts_with(
        fmt::format("the blob {} can not be read", b.digest())));
    // not a regular file: a FIFO would block the read
    fs::remove(path);
    REQUIRE(mkfifo(path.c_str(), 0600) == 0);
    REQUIRE_FALSE(s.read_blob(b.digest()));
}

TEST_CASE("store: put_file", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const std::string content(3u << 20, 's');
    write(dir / "image.squashfs", content);

    std::uint64_t last = 0;
    auto st = s.put_file(dir / "image.squashfs",
                         [&last](std::uint64_t copied) { last = copied; });
    REQUIRE(st);
    REQUIRE(st->kind == uenv::storage::kind_t::squashfs);
    REQUIRE(st->size == content.size());
    REQUIRE(st->digest == oci::digest::sha256(util::sha256_string(content)));
    const auto d = *st->digest;
    REQUIRE(st->file == s.blob_file(d));
    REQUIRE(last == content.size());
    REQUIRE(util::read_file(*st->file).value() == content);
    // the source is copied, not moved
    REQUIRE(fs::exists(dir / "image.squashfs"));
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());

    // a file that is in the store: it is made new
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(48);
    fs::last_write_time(*st->file, old);
    REQUIRE(s.put_file(dir / "image.squashfs").value().digest == d);
    REQUIRE(fs::last_write_time(*st->file) > old + std::chrono::hours(47));
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());

    // a blob that was damaged, for example cut short: the copy replaces it
    write(*st->file, "cut");
    std::ifstream open_blob{*st->file};
    auto again = s.put_file(dir / "image.squashfs");
    REQUIRE(again);
    REQUIRE(again->digest == d);
    REQUIRE(again->size == content.size());
    REQUIRE(util::read_file(*again->file).value() == content);
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());
    // a file that is open, for example by a mount, is not changed
    std::string seen;
    std::getline(open_blob, seen);
    REQUIRE(seen == "cut");

    // a file that can not be read
    auto r = s.put_file(dir / "none");
    REQUIRE_FALSE(r);
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());
}

TEST_CASE("store: put_download", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const std::string content(1u << 20, 'd');
    const auto d = oci::digest::sha256(util::sha256_string(content));
    const auto tmp = dir / "repo" / "v2" / "tmp";

    // write is given a file in tmp/, and the file becomes the blob
    fs::path given;
    auto st = s.put_download(
        d, [&](const fs::path& part) -> util::expected<void, std::string> {
            given = part;
            REQUIRE(part.parent_path() == tmp);
            REQUIRE_FALSE(s.has_blob(d));
            write(part, content);
            return {};
        });
    REQUIRE(st);
    REQUIRE(st->kind == uenv::storage::kind_t::squashfs);
    REQUIRE(st->size == content.size());
    REQUIRE(st->digest == d);
    REQUIRE(st->file == s.blob_file(d));
    REQUIRE(util::read_file(*st->file).value() == content);
    REQUIRE_FALSE(fs::exists(given));
    REQUIRE(files_in(tmp).empty());

    // a blob that is in the store is replaced
    write(*st->file, "cut");
    REQUIRE(s.put_download(
        d, [&](const fs::path& part) -> util::expected<void, std::string> {
            write(part, content);
            return {};
        }));
    REQUIRE(util::read_file(*s.blob_file(d)).value() == content);

    // an error of write: no blob, and no file in tmp/
    const auto other = oci::digest::sha256(util::sha256_string("other"));
    auto r = s.put_download(
        other, [&](const fs::path& part) -> util::expected<void, std::string> {
            write(part, "half");
            return util::unexpected{std::string{"the download failed"}};
        });
    REQUIRE_FALSE(r);
    REQUIRE(r.error() == "the download failed");
    REQUIRE_FALSE(s.has_blob(other));
    REQUIRE(files_in(tmp).empty());

    // a write that makes no file
    r = s.put_download(
        other, [](const fs::path&) -> util::expected<void, std::string> {
            return {};
        });
    REQUIRE_FALSE(r);
    REQUIRE_FALSE(s.has_blob(other));
}

TEST_CASE("store: link_file and find_link", "[store]") {
    const auto dir = util::make_temp_dir().value();
    const std::string content(3u << 20, 'l');
    write(dir / "image.squashfs", content);
    const auto d = oci::digest::sha256(util::sha256_string(content));
    const auto tmp = dir / "repo" / "v2" / "tmp";
    auto same_file = [](const fs::path& a, const fs::path& b) {
        return fs::equivalent(a, b);
    };
    {
        auto s = store::create(dir / "repo").value();
        // a file that was not linked is not found, and is not read
        REQUIRE_FALSE(s.find_link(dir / "image.squashfs"));

        // an old file: the blob is made new, so that the maintenance keeps
        // it until it is recorded
        const auto old =
            fs::file_time_type::clock::now() - std::chrono::hours(48);
        fs::last_write_time(dir / "image.squashfs", old);
        std::uint64_t last = 0;
        auto st = s.link_file(dir / "image.squashfs",
                              [&last](std::uint64_t n) { last = n; });
        REQUIRE(st);
        REQUIRE(st->size == content.size());
        REQUIRE(st->digest == d);
        REQUIRE(st->file == s.blob_file(d));
        REQUIRE(last == content.size());
        REQUIRE(fs::last_write_time(*st->file) > old + std::chrono::hours(47));
        // the blob is the source: a link, not a copy
        REQUIRE(same_file(*st->file, dir / "image.squashfs"));
        REQUIRE(fs::hard_link_count(dir / "image.squashfs") == 2);
        REQUIRE(files_in(tmp).empty());

        // found by its inode, in the same store
        auto found = s.find_link(dir / "image.squashfs");
        REQUIRE(found);
        REQUIRE(found->digest == d);
        REQUIRE(found->size == content.size());
        REQUIRE(found->file == st->file);

        // a second link of a file that is the blob: nothing changes
        REQUIRE(s.link_file(dir / "image.squashfs").value().digest == d);
        REQUIRE(fs::hard_link_count(dir / "image.squashfs") == 2);
        REQUIRE(files_in(tmp).empty());
    }
    {
        // found by a store that is opened later, also to read
        auto s = store::open(dir / "repo", util::sqlite::open_mode::readonly)
                     .value();
        auto found = s.find_link(dir / "image.squashfs");
        REQUIRE(found);
        REQUIRE(found->digest == d);
        REQUIRE_FALSE(s.link_file(dir / "image.squashfs"));
    }
    {
        auto s = store::open(dir / "repo", util::sqlite::open_mode::readwrite)
                     .value();
        REQUIRE(s.find_link(dir / "image.squashfs"));
        // a copy with the same bytes is a different file: it is not found.
        // Its link replaces the blob, as put_file does.
        fs::copy_file(dir / "image.squashfs", dir / "copy.squashfs");
        REQUIRE_FALSE(s.find_link(dir / "copy.squashfs"));
        REQUIRE(s.link_file(dir / "copy.squashfs").value().digest == d);
        REQUIRE(same_file(*s.blob_file(d), dir / "copy.squashfs"));
        REQUIRE(s.find_link(dir / "copy.squashfs"));
        // the file that was the blob is not found any more
        REQUIRE_FALSE(s.find_link(dir / "image.squashfs"));
        REQUIRE(fs::hard_link_count(dir / "image.squashfs") == 1);

        // a blob that another store replaced is not found
        fs::create_hard_link(dir / "copy.squashfs", dir / "copy.extra");
        {
            auto other = store::open(dir / "repo", mode::readwrite).value();
            fs::copy_file(dir / "image.squashfs", dir / "third.squashfs");
            REQUIRE(other.link_file(dir / "third.squashfs"));
        }
        REQUIRE(fs::hard_link_count(dir / "copy.squashfs") == 2);
        REQUIRE_FALSE(s.find_link(dir / "copy.squashfs"));

        // a blob that another process removed is not found
        fs::remove(*s.blob_file(d));
        REQUIRE_FALSE(s.find_link(dir / "copy.squashfs"));

        // a file that does not exist, and a directory
        REQUIRE_FALSE(s.link_file(dir / "none"));
        REQUIRE_FALSE(s.link_file(dir));
        REQUIRE_FALSE(s.find_link(dir / "none"));
        REQUIRE(files_in(tmp).empty());
    }
}

TEST_CASE("store: create_beside_v1", "[store]") {
    const auto dir = util::make_temp_dir().value();
    // only a repository with a v1 part
    REQUIRE_FALSE(store::create_beside_v1(dir / "none"));
    fs::create_directories(dir / "empty");
    REQUIRE_FALSE(store::create_beside_v1(dir / "empty"));
    write(dir / "file", "x");
    REQUIRE_FALSE(store::create_beside_v1(dir / "file"));

    fs::create_directories(dir / "v1");
    write(dir / "v1" / "index.db", "");
    REQUIRE_FALSE(store::create(dir / "v1"));
    REQUIRE(store::create_beside_v1(dir / "v1"));
    REQUIRE(uenv::inspect_repo(dir / "v1") == uenv::repo_layout::v2);
    // the v1 part is not changed
    REQUIRE(fs::file_size(dir / "v1" / "index.db") == 0);
    // a v2 part that exists is opened
    REQUIRE(store::create_beside_v1(dir / "v1"));
}

TEST_CASE("store: add and load", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto tools = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
    const auto index = put_image(s, "my-env",
                                 {{n("base"), mp("/user-environment"), base},
                                  {n("tools"), mp("/opt/tools"), tools}});

    // an image
    REQUIRE(s.add({}, index));
    auto images = s.images({});
    REQUIRE(images);
    REQUIRE(images->size() == 1u);
    const auto& r = images->front();
    REQUIRE(r.digest == index);
    REQUIRE(r.label.name == n("my-env"));
    REQUIRE(r.label.meta.at(n("system")) == "daint");
    REQUIRE(r.layers.size() == 2u);
    // in the order of the index: by mount point
    REQUIRE(r.layers[0].alias == n("tools"));
    REQUIRE(r.layers[0].mount == mp("/opt/tools"));
    REQUIRE(r.layers[0].layer.digest == *tools.digest());
    REQUIRE(r.layers[0].layer.squashfs == *tools.store.digest);
    REQUIRE(r.layers[0].layer.squashfs_size == 8u);
    REQUIRE(r.layers[1].alias == n("base"));
    // the size is that of each blob that the image refers to
    std::uint64_t size = 0;
    const auto blobs = s.blobs_of(index).value();
    for (const auto& b : blobs) {
        size += fs::file_size(s.blob_file(b).value());
    }
    REQUIRE(blobs.size() == 10u);
    REQUIRE(r.size == size);

    // a layer on its own
    REQUIRE(s.add({}, *tools.digest()));
    auto layers = s.standalone_layers({});
    REQUIRE(layers);
    REQUIRE(layers->size() == 1u);
    REQUIRE(layers->front().layer.label.name == n("tools"));
    // the layer manifest, the layer config and the file system image
    const auto layer_blobs = s.blobs_of(*tools.digest()).value();
    REQUIRE(layer_blobs.size() == 3u);
    std::uint64_t layer_size = 0;
    for (const auto& b : layer_blobs) {
        layer_size += fs::file_size(s.blob_file(b).value());
    }
    REQUIRE(layers->front().size == layer_size);

    // the file of each layer is its blob in the store
    auto loaded = s.load(index);
    REQUIRE(loaded);
    for (const auto& l : loaded->object.as_image().layers()) {
        REQUIRE(l.layer.store.file ==
                s.blob_file(*l.layer.store.digest).value());
    }
}

TEST_CASE("store: add refuses an object with a missing blob", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto index =
        put_image(s, "my-env", {{n("base"), mp("/user-environment"), base}});

    // the file system image is not read by the load: record checks it
    const auto squashfs = s.blob_file(*base.store.digest).value();
    fs::remove(squashfs);
    auto r = s.add({}, index);
    REQUIRE_FALSE(r);
    REQUIRE(r.error().starts_with(fmt::format(
        "the blob {} of {} is not in the store", *base.store.digest, index)));
    // a file of the wrong size
    write(squashfs, "ba");
    r = s.add({}, index);
    REQUIRE_FALSE(r);
    REQUIRE(r.error() ==
            fmt::format("the blob {} of {} has 2 bytes in the store, and its "
                        "descriptor says 4",
                        *base.store.digest, index));
    // the empty blob, which is not read
    write(squashfs, "base");
    fs::remove(s.blob_file(oci::empty_config_descriptor().digest).value());
    REQUIRE_FALSE(s.add({}, index));
    // a blob that the load reads
    REQUIRE(s.put_bytes(oci::blob::make(oci::empty_config_body)));
    fs::remove(s.blob_file(base.manifest->digest).value());
    REQUIRE_FALSE(s.add({}, index));

    REQUIRE(s.images({}).value().empty());
    REQUIRE(s.standalone_layers({}).value().empty());
}

TEST_CASE("store: add stores the blobs, then records", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    write(dir / "tools", "tools fs");
    const auto cfg = fixtures::layer_config("tools", "/opt/tools");

    SECTION("after put_file") {
        const auto st = s.put_file(dir / "tools").value();
        const auto o = of::make_layer_objects(cfg, st).value();
        REQUIRE(s.add({o.config, o.manifest}, o.manifest.digest()));
        REQUIRE(s.has_blob(o.config.digest()));
        REQUIRE(s.has_blob(o.manifest.digest()));
        auto layers = s.standalone_layers({}).value();
        REQUIRE(layers.size() == 1u);
        REQUIRE(layers[0].layer.digest == o.manifest.digest());
        REQUIRE(layers[0].layer.squashfs == *st.digest);
        // again: one record
        REQUIRE(s.add({o.config, o.manifest}, o.manifest.digest()));
        REQUIRE(s.standalone_layers({}).value().size() == 1u);
    }
    SECTION("before put_file") {
        // the objects of the file, before it is in the store
        const std::string content{"tools fs"};
        const uenv::storage st{
            .size = content.size(),
            .digest = oci::digest::sha256(util::sha256_string(content))};
        const auto o = of::make_layer_objects(cfg, st).value();
        auto r = s.add({o.config, o.manifest}, o.manifest.digest());
        REQUIRE_FALSE(r);
        REQUIRE(r.error().starts_with(
            fmt::format("the blob {} of {} is not in the store", *st.digest,
                        o.manifest.digest())));
        REQUIRE(s.standalone_layers({}).value().empty());
        // the same objects, after the put
        REQUIRE(s.put_file(dir / "tools").value().digest == st.digest);
        REQUIRE(s.add({o.config, o.manifest}, o.manifest.digest()));
    }
    SECTION("an object that is not in blobs") {
        const auto st = s.put_file(dir / "tools").value();
        const auto o = of::make_layer_objects(cfg, st).value();
        // the layer manifest is not stored: the object can not be read
        REQUIRE_FALSE(s.add({o.config}, o.manifest.digest()));
        REQUIRE(s.standalone_layers({}).value().empty());
        // the blobs that were given are stored, with no record: the
        // maintenance deletes them if no add records them
        REQUIRE(s.has_blob(o.config.digest()));
        REQUIRE(s.add({o.manifest}, o.manifest.digest()));
        REQUIRE(s.standalone_layers({}).value().size() == 1u);
    }
}

TEST_CASE("store: add a file system image as a layer or an image", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    write(dir / "tools.squashfs", "tools fs");
    const auto cfg = fixtures::layer_config("tools", "/opt/tools");
    const std::map<uenv::name, std::string> meta{{n("system"), "daint"}};
    const auto st = s.put_file(dir / "tools.squashfs").value();

    SECTION("a layer on its own") {
        const auto a = of::make_added_objects(cfg, st, meta, true).value();
        REQUIRE(s.add(a.blobs, a.digest));
        auto layers = s.standalone_layers({}).value();
        REQUIRE(layers.size() == 1u);
        REQUIRE(layers[0].layer.digest == a.digest);
        REQUIRE(layers[0].layer.squashfs == *st.digest);
        REQUIRE(s.images({}).value().empty());
    }
    SECTION("an image") {
        const auto a = of::make_added_objects(cfg, st, meta, false).value();
        REQUIRE(s.add(a.blobs, a.digest));
        auto images = s.images({}).value();
        REQUIRE(images.size() == 1u);
        REQUIRE(images[0].digest == a.digest);
        REQUIRE(images[0].label.meta.at(n("system")) == "daint");
        REQUIRE(images[0].label.meta.at(n("uarch")) == "zen2");
        REQUIRE(images[0].layers.size() == 1u);
        REQUIRE(images[0].layers[0].layer.squashfs == *st.digest);
        // the layer is not recorded on its own
        REQUIRE(s.standalone_layers({}).value().empty());
    }
}

TEST_CASE("store: remove", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto tools = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
    const auto index = put_image(s, "my-env",
                                 {{n("base"), mp("/user-environment"), base},
                                  {n("tools"), mp("/opt/tools"), tools}});
    REQUIRE(s.add({}, index));
    REQUIRE(s.add({}, *tools.digest()));

    // the blobs of tools are kept for the layer on its own
    auto released = s.remove(index);
    REQUIRE(released);
    REQUIRE(released->size() == 7u);
    for (const auto& b : *released) {
        REQUIRE_FALSE(s.has_blob(b));
    }
    REQUIRE(s.has_blob(*tools.store.digest));
    REQUIRE_FALSE(s.has_blob(*base.store.digest));

    REQUIRE(s.remove(*tools.digest()).value().size() == 3u);
    REQUIRE(files_in(dir / "repo" / "v2" / "blobs" / "sha256").empty());
    // a digest that is not recorded
    REQUIRE_FALSE(s.remove(index));
}

TEST_CASE("store: a repository opened to read is not written", "[store]") {
    const auto dir = util::make_temp_dir().value();
    const auto index = [&dir] {
        auto s = store::create(dir / "repo").value();
        const auto base =
            put_layer(s, dir, "base", "/user-environment", "base");
        const auto d = put_image(s, "my-env",
                                 {{n("base"), mp("/user-environment"), base}});
        REQUIRE(s.add({}, d));
        return d;
    }();
    auto s = store::open(dir / "repo", mode::readonly).value();
    const auto message = fmt::format(
        "the repository {} was opened to read only", (dir / "repo").string());
    const auto b = oci::blob::make(std::string_view{"new"});
    REQUIRE(s.put_bytes(b).error() == message);
    write(dir / "file", "new");
    REQUIRE(s.put_file(dir / "file").error() == message);
    REQUIRE(s.put_download(
                 b.digest(),
                 [](const fs::path&) -> util::expected<void, std::string> {
                     FAIL("put_download wrote");
                     return {};
                 })
                .error() == message);
    REQUIRE(s.add({}, index).error() == message);
    REQUIRE(s.add({b}, index).error() == message);
    REQUIRE(s.remove(index).error() == message);
    REQUIRE_FALSE(s.has_blob(b.digest()));
    REQUIRE(s.images({}).value().size() == 1u);
    // it can be read
    REQUIRE(s.load(index));
}

//
// update
//

namespace {

// an image my-env of the layers base and tools, and tools on its own, all
// recorded
struct maintained {
    fs::path dir = util::make_temp_dir().value();
    store s = store::create(dir / "repo").value();
    uenv::layer base = put_layer(s, dir, "base", "/user-environment", "base");
    uenv::layer tools = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
    oci::digest index = put_image(s, "my-env",
                                  {{n("base"), mp("/user-environment"), base},
                                   {n("tools"), mp("/opt/tools"), tools}});

    maintained() {
        REQUIRE(s.add({}, index));
        REQUIRE(s.add({}, *tools.digest()));
    }

    fs::path v2() const {
        return dir / "repo" / "v2";
    }
};

void make_old(const fs::path& p) {
    fs::last_write_time(p, fs::file_time_type::clock::now() -
                               std::chrono::hours(48));
}

std::vector<std::string> names(const std::vector<fs::path>& v) {
    std::vector<std::string> out;
    for (const auto& p : v) {
        out.push_back(p.filename().string());
    }
    return out;
}

// the entries of index.json: the tag of each, and the entry
std::map<std::string, oci::descriptor> index_json(const fs::path& v2) {
    auto index =
        oci::parse_index(util::read_file(v2 / "index.json").value()).value();
    std::map<std::string, oci::descriptor> out;
    for (const auto& d : index.manifests) {
        out.insert_or_assign(
            d.annotations.at(std::string{oci::annotation_ref_name}), d);
    }
    return out;
}

} // namespace

TEST_CASE("store: update writes index.json", "[store]") {
    maintained m;
    auto r = m.s.update();
    REQUIRE(r);
    REQUIRE(r->missing.empty());
    REQUIRE(r->pruned.empty());
    REQUIRE(r->released == 0u);
    REQUIRE(r->recent.empty());
    REQUIRE(files_in(m.v2() / "tmp").empty());

    // the image and the layer on its own, by their tags
    const auto image = m.s.images({}).value().front();
    const auto image_tag = of::make_tag(image.label, m.index).value().string();
    const auto layer_tag =
        of::make_tag(m.tools.label, *m.tools.digest()).value().string();
    const auto entries = index_json(m.v2());
    REQUIRE(entries.size() == 2u);
    const auto& i = entries.at(image_tag);
    REQUIRE(i.digest == m.index);
    REQUIRE(i.media_type == oci::media_type_index);
    REQUIRE(i.artifact_type == std::string{of::artifact_type_image});
    REQUIRE(i.size == fs::file_size(m.s.blob_file(m.index).value()));
    const auto& l = entries.at(layer_tag);
    REQUIRE(l.digest == *m.tools.digest());
    REQUIRE(l.media_type == oci::media_type_manifest);
    REQUIRE(l.artifact_type == std::string{of::artifact_type_layer});
}

TEST_CASE("store: update deletes the records of missing blobs", "[store]") {
    maintained m;
    // the image refers to the squashfs of base, which the layer on its own
    // does not
    fs::remove(m.s.blob_file(*m.base.store.digest).value());
    const auto files = files_in(m.v2() / "blobs" / "sha256");

    // a dry run changes nothing, and gives the report of the update
    auto dry = m.s.update({.force = true, .dry_run = true});
    REQUIRE(dry);
    REQUIRE(files_in(m.v2() / "blobs" / "sha256") == files);
    REQUIRE(m.s.images({}).value().size() == 1u);

    auto r = m.s.update({.force = true});
    REQUIRE(r);
    REQUIRE(r->missing.size() == 1u);
    REQUIRE(r->missing[0].digest == m.index);
    REQUIRE(r->missing[0].label.name == n("my-env"));
    REQUIRE_FALSE(r->missing[0].layer);
    // the blobs of the image that the layer on its own does not use: the
    // index, the wrapper, the image config, the empty blob, and the layer
    // manifest and the layer config of base
    REQUIRE(r->pruned.size() == 6u);
    REQUIRE(names(dry->pruned) == names(r->pruned));
    REQUIRE(dry->released == r->released);
    REQUIRE(dry->missing.size() == 1u);

    REQUIRE(m.s.images({}).value().empty());
    REQUIRE(m.s.standalone_layers({}).value().size() == 1u);
    REQUIRE(files_in(m.v2() / "blobs" / "sha256").size() == 3u);
    REQUIRE(m.s.load(*m.tools.digest()));
    const auto entries = index_json(m.v2());
    REQUIRE(entries.size() == 1u);
    REQUIRE(entries.begin()->second.digest == *m.tools.digest());
}

TEST_CASE("store: update keeps what changed in the grace period", "[store]") {
    maintained m;
    const auto unused = oci::blob::make(std::string_view{"not recorded"});
    REQUIRE(m.s.put_bytes(unused));
    const auto blob = m.s.blob_file(unused.digest()).value();
    const auto part = m.v2() / "tmp" / "abc.12345678.part";
    write(part, "half a download");

    // new: kept
    auto r = m.s.update();
    REQUIRE(r);
    REQUIRE(r->pruned.empty());
    REQUIRE(names(r->recent) == std::vector<std::string>{unused.digest().hex(),
                                                         "abc.12345678.part"});
    REQUIRE(fs::exists(blob));
    REQUIRE(fs::exists(part));

    // a time in the future, from a clock that was wrong, is not new
    fs::last_write_time(blob, fs::file_time_type::clock::now() +
                                  std::chrono::hours(48));
    make_old(part);
    r = m.s.update({.dry_run = true});
    REQUIRE(r);
    REQUIRE(names(r->pruned) == std::vector<std::string>{unused.digest().hex(),
                                                         "abc.12345678.part"});
    REQUIRE(r->released == unused.size() + 15u);
    REQUIRE(r->recent.empty());

    // force deletes what is new
    write(part, "half a download");
    REQUIRE(m.s.put_bytes(unused));
    r = m.s.update({.force = true});
    REQUIRE(r);
    REQUIRE(r->pruned.size() == 2u);
    REQUIRE_FALSE(fs::exists(blob));
    REQUIRE_FALSE(fs::exists(part));
    // what the records use is kept
    REQUIRE(m.s.load(m.index));
}

TEST_CASE("store: update keeps the files that it does not know", "[store]") {
    maintained m;
    for (const auto& p : {m.v2() / "blobs" / "sha256" / "README",
                          m.v2() / "tmp" / "notes.txt"}) {
        write(p, "x");
        make_old(p);
    }
    fs::create_directory(m.v2() / "blobs" / "sha256" / std::string(64, 'a'));
    auto r = m.s.update({.force = true});
    REQUIRE(r);
    REQUIRE(r->pruned.empty());
    REQUIRE(fs::exists(m.v2() / "blobs" / "sha256" / "README"));
    REQUIRE(fs::exists(m.v2() / "tmp" / "notes.txt"));
    REQUIRE(
        fs::is_directory(m.v2() / "blobs" / "sha256" / std::string(64, 'a')));
}

TEST_CASE("store: update of a repository opened to read", "[store]") {
    maintained m;
    fs::remove(m.s.blob_file(*m.base.store.digest).value());
    auto s = store::open(m.dir / "repo", mode::readonly).value();
    // the report of a dry run
    auto r = s.update({.dry_run = true});
    REQUIRE(r);
    REQUIRE(r->missing.size() == 1u);
    auto u = s.update();
    REQUIRE_FALSE(u);
    REQUIRE(u.error() ==
            fmt::format("the repository {} was opened to read only",
                        (m.dir / "repo").string()));
    REQUIRE(m.s.images({}).value().size() == 1u);
}
