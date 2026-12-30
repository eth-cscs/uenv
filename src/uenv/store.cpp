// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <fmt/core.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/types.h>
#include <uenv/layer.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <uenv/store.h>
#include <uenv/uenv.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/lustre.h>
#include <util/sha.h>
#include <util/sqlite.h>

namespace uenv {

namespace fs = std::filesystem;
using util::unexpected;

namespace {

// The state of a repository directory.
// A short hash of <pid>.<hostname>, for the names of the files that a process
// writes in tmp/: processes on different nodes never write the same file. A
// hash has the same length and characters for any host name.
std::string process_hash() {
    char host[256] = {0};
    gethostname(host, sizeof(host) - 1);
    return util::sha256_string(fmt::format("{}.{}", getpid(), host))
        .string()
        .substr(0, 8);
}

// Write bytes to the file part, and rename it to path, so that a reader sees
// the whole file or none of it. part is removed on error.
util::expected<void, std::string>
write_renamed(const fs::path& part, const fs::path& path,
              std::span<const std::byte> bytes) {
    std::error_code ec;
    auto fail = [&](std::string message) {
        fs::remove(part, ec);
        return unexpected{std::move(message)};
    };
    std::FILE* f = std::fopen(part.c_str(), "wb");
    if (f == nullptr) {
        return unexpected{fmt::format("unable to write {}: {}", part.string(),
                                      std::strerror(errno))};
    }
    const bool written =
        std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    // a write that the file system refuses late, for example at a quota, is
    // reported by the close
    if (std::fclose(f) != 0 || !written) {
        return fail(fmt::format("unable to write {}: {}", part.string(),
                                std::strerror(errno)));
    }
    fs::rename(part, path, ec);
    if (ec) {
        return fail(fmt::format("unable to move {} to {}: {}", part.string(),
                                path.string(), ec.message()));
    }
    return {};
}

std::span<const std::byte> bytes_of(std::string_view text) {
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

layer_record layer_record_of(const layer& l) {
    // a layer that was loaded from a store has a layer manifest and a
    // digest of its file system image
    return layer_record{.digest = *l.digest(),
                        .label = l.label,
                        .mount = l.mount,
                        .relocatable = l.relocatable,
                        .squashfs = *l.store.digest,
                        .squashfs_size = l.store.size};
}

// the error of a repository that has only a v1 part
std::string out_of_date(const fs::path& root) {
    return fmt::format(
        "the repository {0} is out of date: update it with `uenv repo update "
        "{0}`",
        root.string());
}

} // namespace

repo_layout inspect_repo(const fs::path& root) {
    std::error_code ec;
    if (fs::exists(root / "v2" / "index.db", ec)) {
        return repo_layout::v2;
    }
    if (fs::exists(root / "index.db", ec)) {
        return repo_layout::v1_only;
    }
    if (!fs::exists(root, ec) || fs::is_directory(root, ec)) {
        return repo_layout::none;
    }
    return repo_layout::invalid;
}

store::store(fs::path root, record_db db, bool writable)
    : root_(std::move(root)), db_(std::move(db)), writable_(writable) {
}

util::expected<store, std::string> store::open(const fs::path& root,
                                               util::sqlite::open_mode mode) {
    if (mode == util::sqlite::open_mode::create) {
        return unexpected{fmt::format(
            "the repository {} can not be created by open", root.string())};
    }
    switch (inspect_repo(root)) {
    case repo_layout::v1_only:
        return unexpected{out_of_date(root)};
    case repo_layout::none:
        return unexpected{
            fmt::format("there is no repository at {}", root.string())};
    case repo_layout::invalid:
        return unexpected{fmt::format("{} is not a repository", root.string())};
    case repo_layout::v2:
        break;
    }
    auto db = record_db::open(root / "v2" / "index.db", mode);
    if (!db) {
        return unexpected{std::move(db.error())};
    }
    return store{root, std::move(*db),
                 mode == util::sqlite::open_mode::readwrite};
}

util::expected<store, std::string> store::create(const fs::path& root) {
    switch (inspect_repo(root)) {
    case repo_layout::v2:
        return open(root, util::sqlite::open_mode::readwrite);
    case repo_layout::v1_only:
        return unexpected{out_of_date(root)};
    case repo_layout::invalid:
        return unexpected{fmt::format("{} is not a repository", root.string())};
    case repo_layout::none:
        break;
    }
    return make_v2(root);
}

util::expected<store, std::string>
store::create_beside_v1(const fs::path& root) {
    switch (inspect_repo(root)) {
    case repo_layout::v2:
        return open(root, util::sqlite::open_mode::readwrite);
    case repo_layout::none:
        return unexpected{
            fmt::format("there is no repository at {}", root.string())};
    case repo_layout::invalid:
        return unexpected{fmt::format("{} is not a repository", root.string())};
    case repo_layout::v1_only:
        break;
    }
    return make_v2(root);
}

util::expected<store, std::string> store::make_v2(const fs::path& root) {
    // Each step can be made again, and the database is made last: it marks the
    // v2 part as complete. Thus a create that stops is completed by the next
    // one, and two creates at the same time make one repository.
    const auto v2 = root / "v2";
    std::error_code ec;
    fs::create_directories(v2, ec);
    if (ec) {
        return unexpected{
            fmt::format("unable to create {}: {}", v2.string(), ec.message())};
    }
    // before anything is made in v2/, which inherits the striping
    if (lustre::is_lustre(v2)) {
        if (auto p = lustre::load_path(v2, {})) {
            if (!lustre::is_striped(*p)) {
                lustre::set_striping(*p, lustre::default_striping);
            }
        }
    }
    for (const auto& dir : {v2 / "blobs" / "sha256", v2 / "tmp"}) {
        fs::create_directories(dir, ec);
        if (ec) {
            return unexpected{fmt::format("unable to create {}: {}",
                                          dir.string(), ec.message())};
        }
    }
    const auto hash = process_hash();
    // with no database, the v2 part is not complete: the files are written
    // again, with the same content
    if (auto r = write_renamed(
            v2 / "tmp" / fmt::format("oci-layout.{}.part", hash),
            v2 / "oci-layout", bytes_of(R"({"imageLayoutVersion":"1.0.0"})"));
        !r) {
        return unexpected{std::move(r.error())};
    }
    // an empty index: the maintenance of the repository writes the images
    auto index = oci_format::encode(oci::image_index{});
    if (!index) {
        return unexpected{std::move(index.error())};
    }
    if (auto r =
            write_renamed(v2 / "tmp" / fmt::format("index.json.{}.part", hash),
                          v2 / "index.json", index->bytes());
        !r) {
        return unexpected{std::move(r.error())};
    }
    auto db = record_db::open(v2 / "index.db", util::sqlite::open_mode::create);
    if (!db) {
        return unexpected{std::move(db.error())};
    }
    return store{root, std::move(*db), true};
}

const fs::path& store::root() const {
    return root_;
}

fs::path store::blob_path(const oci::digest& d) const {
    return root_ / "v2" / "blobs" / d.algorithm() / d.hex();
}

bool store::has_blob(const oci::digest& d) const {
    std::error_code ec;
    return fs::is_regular_file(blob_path(d), ec);
}

std::optional<fs::path> store::blob_file(const oci::digest& d) const {
    if (!has_blob(d)) {
        return std::nullopt;
    }
    return blob_path(d);
}

util::expected<void, std::string> store::check_writable() const {
    if (!writable_) {
        return unexpected{fmt::format(
            "the repository {} was opened to read only", root_.string())};
    }
    return {};
}

util::expected<void, std::string> store::put_bytes(const oci::blob& b) {
    if (auto r = check_writable(); !r) {
        return r;
    }
    const auto path = blob_path(b.digest());
    if (has_blob(b.digest())) {
        util::touch(path);
        return {};
    }
    return write_renamed(
        root_ / "v2" / "tmp" /
            fmt::format("{}.{}.part", b.digest().hex(), process_hash()),
        path, b.bytes());
}

util::expected<storage, std::string>
store::put_file(const fs::path& src,
                std::function<void(std::uint64_t)> progress) {
    if (auto r = check_writable(); !r) {
        return unexpected{std::move(r.error())};
    }
    // the digest is known only after the copy
    const auto part =
        root_ / "v2" / "tmp" / fmt::format("import.{}.part", process_hash());
    auto sha = util::copy_file_hashed(src, part, std::move(progress));
    if (!sha) {
        return unexpected{std::move(sha.error())};
    }
    const auto d = oci::digest::sha256(*sha);
    const auto path = blob_path(d);
    // the size of the bytes that were hashed
    std::error_code ec;
    const auto size = fs::file_size(part, ec);
    if (ec) {
        fs::remove(part, ec);
        return unexpected{
            fmt::format("unable to read {}: {}", part.string(), ec.message())};
    }
    // The copy replaces a blob that is in the store: the blob is not read
    // again after it is stored, and can be damaged, for example cut short when
    // the disk was full. The rename is atomic, and a mount of the blob keeps
    // the file that it opened.
    fs::rename(part, path, ec);
    if (ec) {
        fs::remove(part, ec);
        return unexpected{fmt::format("unable to move {} into the store: {}",
                                      src.string(), ec.message())};
    }
    return storage{.size = size, .digest = d, .file = path};
}

util::expected<storage, std::string> store::put_download(
    const oci::digest& d,
    const std::function<util::expected<void, std::string>(const fs::path&)>&
        write) {
    if (auto r = check_writable(); !r) {
        return unexpected{std::move(r.error())};
    }
    const auto part = root_ / "v2" / "tmp" /
                      fmt::format("{}.{}.part", d.hex(), process_hash());
    std::error_code ec;
    fs::remove(part, ec);
    auto fail = [&part](std::string why) {
        std::error_code e;
        fs::remove(part, e);
        return unexpected{std::move(why)};
    };
    if (auto r = write(part); !r) {
        return fail(std::move(r.error()));
    }
    const auto size = fs::file_size(part, ec);
    if (ec) {
        return fail(
            fmt::format("unable to read {}: {}", part.string(), ec.message()));
    }
    const auto path = blob_path(d);
    fs::rename(part, path, ec);
    if (ec) {
        return fail(fmt::format("unable to move the blob {} into the store: {}",
                                d, ec.message()));
    }
    return storage{.size = size, .digest = d, .file = path};
}

std::optional<storage> store::find_link(const fs::path& src) {
    struct stat st{};
    // a file with one name is not a blob
    if (::stat(src.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_nlink < 2) {
        return std::nullopt;
    }
    if (!links_) {
        // the blobs with more than one name, by their inode: made one time
        // for each store, and kept up to date by link_file
        links_.emplace();
        std::error_code ec;
        for (const auto& e :
             fs::directory_iterator(root_ / "v2" / "blobs" / "sha256", ec)) {
            struct stat b{};
            if (::stat(e.path().c_str(), &b) != 0 || !S_ISREG(b.st_mode) ||
                b.st_nlink < 2) {
                continue;
            }
            if (auto d = oci::digest::parse("sha256:" +
                                            e.path().filename().string())) {
                links_->emplace(inode{b.st_dev, b.st_ino}, *d);
            }
        }
    }
    const auto it = links_->find(inode{st.st_dev, st.st_ino});
    if (it == links_->end()) {
        return std::nullopt;
    }
    // another process can change the store: the blob must still be src
    const auto path = blob_path(it->second);
    struct stat b{};
    if (::stat(path.c_str(), &b) != 0 || b.st_dev != st.st_dev ||
        b.st_ino != st.st_ino) {
        links_->erase(it);
        return std::nullopt;
    }
    return storage{.size = static_cast<std::uint64_t>(st.st_size),
                   .digest = it->second,
                   .file = path};
}

util::expected<storage, std::string>
store::link_file(const fs::path& src,
                 std::function<void(std::uint64_t)> progress) {
    if (auto r = check_writable(); !r) {
        return unexpected{std::move(r.error())};
    }
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) {
        return unexpected{
            fmt::format("{} is not a regular file", src.string())};
    }
    // the link is made before the hash, so that the bytes that are hashed are
    // the bytes of the blob
    const auto part =
        root_ / "v2" / "tmp" / fmt::format("link.{}.part", process_hash());
    fs::remove(part, ec);
    fs::create_hard_link(src, part, ec);
    if (ec) {
        return unexpected{fmt::format("unable to link {} into the store: {}",
                                      src.string(), ec.message())};
    }
    auto fail = [&](std::string message) {
        fs::remove(part, ec);
        return unexpected{std::move(message)};
    };
    auto sha = util::sha256_file(part, std::move(progress));
    if (!sha) {
        return fail(std::move(sha.error()));
    }
    const auto d = oci::digest::sha256(*sha);
    const auto size = fs::file_size(part, ec);
    if (ec) {
        return fail(
            fmt::format("unable to read {}: {}", part.string(), ec.message()));
    }
    // the modification time of a blob that is not recorded yet is now, so that
    // the maintenance does not delete it before it is recorded. The file is
    // also src, which gets the same time.
    util::touch(part);
    const auto path = blob_path(d);
    // As with put_file, the link replaces a blob that is in the store. When
    // the blob is already src, the rename does nothing, and part stays.
    fs::rename(part, path, ec);
    if (ec) {
        return fail(fmt::format("unable to move {} into the store: {}",
                                src.string(), ec.message()));
    }
    fs::remove(part, ec);
    if (links_) {
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0) {
            links_->insert_or_assign(inode{st.st_dev, st.st_ino}, d);
        }
    }
    return storage{.size = size, .digest = d, .file = path};
}

util::expected<std::string, std::string>
store::read_blob(const oci::digest& d) const {
    if (!has_blob(d)) {
        return unexpected{fmt::format("the blob {} is not in the store", d)};
    }
    auto bytes = util::read_regular_file(blob_path(d), max_read_size);
    if (!bytes) {
        return unexpected{fmt::format(
            "the blob {} can not be read: it is larger than {} bytes, or it is "
            "not a regular file",
            d, max_read_size)};
    }
    if (oci::blob::make(*bytes).digest() != d) {
        return unexpected{fmt::format(
            "the blob {} in the store does not have its digest", d)};
    }
    return std::move(*bytes);
}

util::expected<oci_format::loaded_object, std::string>
store::load(const oci::digest& d) const {
    return oci_format::load_object(
        d, [this](const oci::digest& b) { return read_blob(b); },
        // the path also if the file is missing: a start checks each file
        [this](const oci::digest& b) -> std::optional<fs::path> {
            return blob_path(b);
        });
}

util::expected<void, std::string>
store::add(const std::vector<oci::blob>& blobs, const oci::digest& d) {
    // the blobs first, and the record last
    for (const auto& b : blobs) {
        if (auto r = put_bytes(b); !r) {
            return r;
        }
    }
    return record(d);
}

util::expected<void, std::string> store::record(const oci::digest& d) {
    if (auto r = check_writable(); !r) {
        return r;
    }
    auto loaded = load(d);
    if (!loaded) {
        return unexpected{std::move(loaded.error())};
    }
    // each blob is in the store, with its size: the file system images are
    // not read by the load
    std::uint64_t size = 0;
    std::vector<oci::digest> blobs;
    for (const auto& b : loaded->descriptors) {
        std::error_code ec;
        const auto n = fs::file_size(blob_path(b.digest), ec);
        if (ec) {
            return unexpected{
                fmt::format("the blob {} of {} is not in the store: {}",
                            b.digest, d, ec.message())};
        }
        if (n != b.size) {
            return unexpected{fmt::format(
                "the blob {} of {} has {} bytes in the store, and its "
                "descriptor says {}",
                b.digest, d, n, b.size)};
        }
        size += n;
        blobs.push_back(b.digest);
    }

    const auto added = uenv_date::now();
    const auto& object = loaded->object;
    if (object.is_layer()) {
        return db_.add(
            standalone_layer{.layer = layer_record_of(object.as_layer()),
                             .added = added,
                             .size = size},
            blobs);
    }
    const auto& img = object.as_image();
    image_record r{.digest = d,
                   .label = img.label(),
                   .added = added,
                   .size = size,
                   .layers = {}};
    for (const auto& l : img.layers()) {
        r.layers.push_back(image_layer{.alias = l.alias,
                                       .mount = l.mount,
                                       .layer = layer_record_of(l.layer)});
    }
    return db_.add(r, blobs);
}

util::expected<std::vector<oci::digest>, std::string>
store::remove(const oci::digest& d) {
    if (auto r = check_writable(); !r) {
        return unexpected{std::move(r.error())};
    }
    auto released = db_.remove(d);
    if (!released) {
        return released;
    }
    for (const auto& b : *released) {
        std::error_code ec;
        fs::remove(blob_path(b), ec);
        if (ec) {
            spdlog::warn("unable to delete the blob {}: {}",
                         blob_path(b).string(), ec.message());
        }
    }
    return released;
}

util::expected<update_report, std::string>
store::update(const update_options& options) {
    if (!options.dry_run) {
        if (auto r = check_writable(); !r) {
            return unexpected{std::move(r.error())};
        }
    }
    update_report report;

    // 1. the records that refer to a blob that is not in the store
    auto images = db_.images({});
    if (!images) {
        return unexpected{std::move(images.error())};
    }
    auto layers = db_.standalone_layers({});
    if (!layers) {
        return unexpected{std::move(layers.error())};
    }
    std::vector<update_report::missing_record> records;
    for (const auto& r : *images) {
        records.push_back(
            {.digest = r.digest, .label = r.label, .layer = false});
    }
    for (const auto& r : *layers) {
        records.push_back(
            {.digest = r.layer.digest, .label = r.layer.label, .layer = true});
    }
    // the blobs that the records that stay use: the same in a dry run
    std::set<std::string> keep;
    for (auto& r : records) {
        auto blobs = db_.blobs_of(r.digest);
        if (!blobs) {
            return unexpected{std::move(blobs.error())};
        }
        const bool missing =
            std::any_of(blobs->begin(), blobs->end(),
                        [this](const auto& b) { return !has_blob(b); });
        if (!missing) {
            for (const auto& b : *blobs) {
                keep.insert(b.hex());
            }
            continue;
        }
        if (!options.dry_run) {
            if (auto x = db_.remove(r.digest); !x) {
                return unexpected{std::move(x.error())};
            }
        }
        report.missing.push_back(std::move(r));
    }

    // 2. the prune
    auto prune = [&](const fs::path& p) {
        if (!options.force && util::modified_within(p, grace_period)) {
            report.recent.push_back(p);
            return;
        }
        std::error_code ec;
        const auto size = fs::file_size(p, ec);
        // a file whose modification time can not be read, or that is gone
        if (ec) {
            return;
        }
        report.pruned.push_back(p);
        report.released += size;
        if (!options.dry_run) {
            fs::remove(p, ec);
            if (ec) {
                spdlog::warn("unable to delete {}: {}", p.string(),
                             ec.message());
            }
        }
    };
    // the regular files in dir that match, in the order of their names
    auto files_in = [](const fs::path& dir, auto&& match) {
        std::vector<fs::path> out;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            std::error_code fec;
            if (e.is_regular_file(fec) && match(e.path())) {
                out.push_back(e.path());
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    const auto v2 = root_ / "v2";
    for (const auto& p : files_in(v2 / "blobs" / "sha256", [](const auto& p) {
             return util::sha256::parse(p.filename().string()).has_value();
         })) {
        if (!keep.contains(p.filename().string())) {
            prune(p);
        }
    }
    for (const auto& p : files_in(v2 / "tmp", [](const auto& p) {
             return p.extension() == ".part";
         })) {
        prune(p);
    }

    // 3. the OCI index
    if (!options.dry_run) {
        if (auto r = write_index_json(); !r) {
            return unexpected{std::move(r.error())};
        }
    }
    return report;
}

util::expected<void, std::string> store::write_index_json() {
    auto images = db_.images({});
    if (!images) {
        return unexpected{std::move(images.error())};
    }
    auto layers = db_.standalone_layers({});
    if (!layers) {
        return unexpected{std::move(layers.error())};
    }
    oci::image_index index;
    auto add = [&](const oci::digest& d, const label_config& label,
                   std::string_view media_type, std::string_view artifact_type)
        -> util::expected<void, std::string> {
        std::error_code ec;
        const auto size = fs::file_size(blob_path(d), ec);
        // deleted by a process that runs at the same time: index.json can be
        // old
        if (ec) {
            return {};
        }
        auto tag = oci_format::make_tag(label, d);
        if (!tag) {
            return unexpected{std::move(tag.error())};
        }
        index.manifests.push_back(oci::descriptor{
            .media_type = std::string{media_type},
            .digest = d,
            .size = size,
            .artifact_type = std::string{artifact_type},
            .annotations = {
                {std::string{oci::annotation_ref_name}, tag->string()}}});
        return {};
    };
    for (const auto& r : *images) {
        if (auto x = add(r.digest, r.label, oci::media_type_index,
                         oci_format::artifact_type_image);
            !x) {
            return x;
        }
    }
    for (const auto& r : *layers) {
        if (auto x =
                add(r.layer.digest, r.layer.label, oci::media_type_manifest,
                    oci_format::artifact_type_layer);
            !x) {
            return x;
        }
    }
    auto bytes = oci_format::encode(index);
    if (!bytes) {
        return unexpected{std::move(bytes.error())};
    }
    const auto v2 = root_ / "v2";
    return write_renamed(v2 / "tmp" /
                             fmt::format("index.json.{}.part", process_hash()),
                         v2 / "index.json", bytes->bytes());
}

util::expected<std::vector<image_record>, std::string>
store::images(const record_query& q) {
    return db_.images(q);
}

util::expected<std::vector<layer_record>, std::string>
store::layers(const record_query& q) {
    return db_.layers(q);
}

util::expected<std::vector<standalone_layer>, std::string>
store::standalone_layers(const record_query& q) {
    return db_.standalone_layers(q);
}

util::expected<std::vector<oci::digest>, std::string>
store::blobs_of(const oci::digest& d) {
    return db_.blobs_of(d);
}

} // namespace uenv
