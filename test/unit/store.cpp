// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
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

using fixtures::mp;
using fixtures::n;
using uenv::store;
using mode = util::sqlite::open_mode;
namespace fs = std::filesystem;
namespace of = uenv::oci_format;

namespace {

void write(const fs::path& p, const std::string& text) {
    std::ofstream f{p, std::ios::binary | std::ios::trunc};
    f << text;
}

std::vector<std::string> files_in(const fs::path& dir) {
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(dir)) {
        out.push_back(e.path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

uenv::layer_config layer_config(const char* name, const char* mount) {
    return uenv::layer_config::make({.name = n(name),
                                     .version = n("1.0"),
                                     .release = n("v1"),
                                     .meta = {{n("uarch"), "zen2"}}},
                                    "", mp(mount), false, false, {},
                                    std::nullopt)
        .value();
}

// A layer in the store: its file system image, a file of text, and its
// objects. Returns the layer, as an image refers to it.
uenv::layer put_layer(store& s, const fs::path& dir, const char* name,
                      const char* mount, const std::string& squashfs) {
    write(dir / name, squashfs);
    const auto d = s.put_file(dir / name).value();
    const uenv::storage st{.size = squashfs.size(), .digest = d};
    const auto cfg = layer_config(name, mount);
    const auto o = of::make_layer_objects(cfg, st).value();
    REQUIRE(s.put_bytes(o.config));
    REQUIRE(s.put_bytes(o.manifest));
    return uenv::layer::make(cfg, st, of::layer_descriptor(o.manifest)).value();
}

// An image of the layers in the store, with its objects in the store.
// Returns the digest of its index.
oci::digest put_image(store& s, const char* name,
                      std::vector<uenv::named_layer> layers) {
    const auto img =
        uenv::make_composed_image(std::nullopt,
                                  {.name = n(name),
                                   .version = n("2.0"),
                                   .release = n("v1"),
                                   .meta = {{n("system"), "daint"}}},
                                  "", std::move(layers), {}, std::nullopt)
            .value();
    const auto o = of::make_image_objects(img).value();
    REQUIRE(s.put_bytes(o.config));
    REQUIRE(s.put_bytes(o.wrapper));
    REQUIRE(s.put_bytes(o.index));
    REQUIRE(s.put_bytes(oci::blob::make(oci::empty_config_body)));
    return o.index.digest();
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
    const auto v1 = fmt::format("the repository {} has only a v1 part: run "
                                "`uenv repo update` to convert it",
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
    REQUIRE(s.put_bytes(b));
    REQUIRE(s.has_blob(b.digest()));
    REQUIRE(s.blob_path(b.digest()) ==
            root / "v2" / "blobs" / "sha256" / b.digest().hex());
    REQUIRE(s.read_blob(b.digest()).value() == "some bytes");
    REQUIRE(files_in(root / "v2" / "tmp").empty());

    // a blob that is in the store is not written again, and it is made new
    const auto path = s.blob_path(b.digest());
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
    auto d = s.put_file(dir / "image.squashfs",
                        [&last](std::uint64_t copied) { last = copied; });
    REQUIRE(d);
    REQUIRE(*d == oci::digest::sha256(util::sha256_string(content)));
    REQUIRE(last == content.size());
    REQUIRE(util::read_file(s.blob_path(*d)).value() == content);
    // the source is copied, not moved
    REQUIRE(fs::exists(dir / "image.squashfs"));
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());

    // a file that is in the store: it is made new
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(48);
    fs::last_write_time(s.blob_path(*d), old);
    REQUIRE(s.put_file(dir / "image.squashfs").value() == *d);
    REQUIRE(fs::last_write_time(s.blob_path(*d)) >
            old + std::chrono::hours(47));
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());

    // a file that can not be read
    auto r = s.put_file(dir / "none");
    REQUIRE_FALSE(r);
    REQUIRE(files_in(dir / "repo" / "v2" / "tmp").empty());
}

TEST_CASE("store: record and load", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto tools = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
    const auto index = put_image(s, "my-env",
                                 {{n("base"), mp("/user-environment"), base},
                                  {n("tools"), mp("/opt/tools"), tools}});

    // an image
    REQUIRE(s.record(index));
    auto images = s.records().images({});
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
    const auto blobs = s.records().blobs_of(index).value();
    for (const auto& b : blobs) {
        size += fs::file_size(s.blob_path(b));
    }
    REQUIRE(blobs.size() == 10u);
    REQUIRE(r.size == size);

    // a layer on its own
    REQUIRE(s.record(*tools.digest()));
    auto layers = s.records().standalone_layers({});
    REQUIRE(layers);
    REQUIRE(layers->size() == 1u);
    REQUIRE(layers->front().layer.label.name == n("tools"));
    // the layer manifest, the layer config and the file system image
    const auto layer_blobs = s.records().blobs_of(*tools.digest()).value();
    REQUIRE(layer_blobs.size() == 3u);
    std::uint64_t layer_size = 0;
    for (const auto& b : layer_blobs) {
        layer_size += fs::file_size(s.blob_path(b));
    }
    REQUIRE(layers->front().size == layer_size);

    // the file of each layer is its blob in the store
    auto loaded = s.load(index);
    REQUIRE(loaded);
    for (const auto& l : loaded->object.as_image().layers()) {
        REQUIRE(l.layer.store.file == s.blob_path(*l.layer.store.digest));
    }
}

TEST_CASE("store: record refuses an object with a missing blob", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto index =
        put_image(s, "my-env", {{n("base"), mp("/user-environment"), base}});

    // the file system image is not read by the load: record checks it
    const auto squashfs = s.blob_path(*base.store.digest);
    fs::remove(squashfs);
    auto r = s.record(index);
    REQUIRE_FALSE(r);
    REQUIRE(r.error().starts_with(fmt::format(
        "the blob {} of {} is not in the store", *base.store.digest, index)));
    // a file of the wrong size
    write(squashfs, "ba");
    r = s.record(index);
    REQUIRE_FALSE(r);
    REQUIRE(r.error() ==
            fmt::format("the blob {} of {} has 2 bytes in the store, and its "
                        "descriptor says 4",
                        *base.store.digest, index));
    // the empty blob, which is not read
    write(squashfs, "base");
    fs::remove(s.blob_path(oci::empty_config_descriptor().digest));
    REQUIRE_FALSE(s.record(index));
    // a blob that the load reads
    REQUIRE(s.put_bytes(oci::blob::make(oci::empty_config_body)));
    fs::remove(s.blob_path(base.manifest->digest));
    REQUIRE_FALSE(s.record(index));

    REQUIRE(s.records().images({}).value().empty());
    REQUIRE(s.records().all_blobs().value().empty());
}

TEST_CASE("store: remove", "[store]") {
    const auto dir = util::make_temp_dir().value();
    auto s = store::create(dir / "repo").value();
    const auto base = put_layer(s, dir, "base", "/user-environment", "base");
    const auto tools = put_layer(s, dir, "tools", "/opt/tools", "tools fs");
    const auto index = put_image(s, "my-env",
                                 {{n("base"), mp("/user-environment"), base},
                                  {n("tools"), mp("/opt/tools"), tools}});
    REQUIRE(s.record(index));
    REQUIRE(s.record(*tools.digest()));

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
        REQUIRE(s.record(d));
        return d;
    }();
    auto s = store::open(dir / "repo", mode::readonly).value();
    const auto message = fmt::format(
        "the repository {} was opened to read only", (dir / "repo").string());
    const auto b = oci::blob::make(std::string_view{"new"});
    REQUIRE(s.put_bytes(b).error() == message);
    write(dir / "file", "new");
    REQUIRE(s.put_file(dir / "file").error() == message);
    REQUIRE(s.record(index).error() == message);
    REQUIRE(s.remove(index).error() == message);
    REQUIRE_FALSE(s.has_blob(b.digest()));
    REQUIRE(s.records().images({}).value().size() == 1u);
    // it can be read
    REQUIRE(s.load(index));
}
