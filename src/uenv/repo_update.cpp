// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <fmt/core.h>
#include <fmt/std.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <sys/stat.h>

#include <oci/digest.h>
#include <uenv/meta.h>
#include <uenv/name.h>
#include <uenv/oci_format.h>
#include <uenv/record_db.h>
#include <uenv/repo_update.h>
#include <uenv/repository.h>
#include <uenv/store.h>
#include <uenv/uenv.h>
#include <uenv/v1_meta.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/sqlite.h>

namespace uenv {

namespace fs = std::filesystem;
using util::unexpected;

namespace {

// The digest of a v1 squashfs file, which the update saves in filestats.json
// next to the file, so that it does not hash the file again. The size, the
// modification time and the inode tell whether it is still the same file.
struct file_id {
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    std::uint64_t inode = 0;

    friend bool operator==(const file_id&, const file_id&) = default;
};

fs::path filestats_path(const fs::path& sqfs) {
    return sqfs.parent_path() / "filestats.json";
}

std::optional<file_id> id_of(const fs::path& sqfs) {
    struct stat st{};
    if (::stat(sqfs.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return std::nullopt;
    }
    return file_id{.size = static_cast<std::uint64_t>(st.st_size),
                   .mtime_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) *
                                   1000000000 +
                               st.st_mtim.tv_nsec,
                   .inode = static_cast<std::uint64_t>(st.st_ino)};
}

// The digest and the size in filestats.json, if the file did not change since
// they were saved. Each other case, also a file that can not be read, gives
// nothing: the file is then hashed.
struct saved_digest {
    oci::digest digest;
    std::uint64_t size;
};
std::optional<saved_digest> read_filestats(const fs::path& sqfs) {
    const auto now = id_of(sqfs);
    if (!now) {
        return std::nullopt;
    }
    auto text = util::read_regular_file(filestats_path(sqfs), 4096);
    if (!text) {
        return std::nullopt;
    }
    const auto j = nlohmann::json::parse(*text, nullptr, false);
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto integer = [&j](const char* key) -> std::optional<nlohmann::json> {
        const auto it = j.find(key);
        if (it == j.end() || !it->is_number_integer()) {
            return std::nullopt;
        }
        return *it;
    };
    const auto size = integer("size");
    const auto mtime = integer("mtime_ns");
    const auto inode = integer("inode");
    const auto sha = j.find("sha256");
    if (!size || !mtime || !inode || sha == j.end() || !sha->is_string()) {
        return std::nullopt;
    }
    const file_id saved{.size = size->get<std::uint64_t>(),
                        .mtime_ns = mtime->get<std::int64_t>(),
                        .inode = inode->get<std::uint64_t>()};
    if (saved != *now) {
        return std::nullopt;
    }
    auto d = oci::digest::parse("sha256:" + sha->get<std::string>());
    if (!d) {
        return std::nullopt;
    }
    return saved_digest{.digest = *d, .size = now->size};
}

// Save the digest of sqfs. An error only costs a hash in the next update.
void write_filestats(const fs::path& sqfs, const oci::digest& d) {
    const auto now = id_of(sqfs);
    if (!now) {
        return;
    }
    const nlohmann::json j{{"size", now->size},
                           {"mtime_ns", now->mtime_ns},
                           {"inode", now->inode},
                           {"sha256", d.hex()}};
    const auto path = filestats_path(sqfs);
    const auto part = fs::path{path.string() + ".part"};
    {
        std::ofstream f{part, std::ios::binary | std::ios::trunc};
        f << j.dump(2) << "\n";
        if (!f.flush()) {
            spdlog::debug("unable to write {}", part.string());
            std::error_code ec;
            fs::remove(part, ec);
            return;
        }
    }
    std::error_code ec;
    fs::rename(part, path, ec);
    if (ec) {
        spdlog::debug("unable to write {}: {}", path.string(), ec.message());
        fs::remove(part, ec);
    }
}

} // namespace

bool has_v1_part(const fs::path& root) {
    std::error_code ec;
    return fs::is_regular_file(root / "index.db", ec);
}

util::expected<update_v2_report, std::string>
repo_update_v2(const fs::path& root, const update_v2_options& options,
               std::function<void(const std::string&)> log) {
    if (!has_v1_part(root)) {
        return unexpected{fmt::format(
            "{} has no v1 part: there is nothing to update", root.string())};
    }
    auto v1 = v1::open_repository(root, v1::repo_open_mode::readonly);
    if (!v1) {
        return unexpected{std::move(v1.error())};
    }
    auto records = v1->query(uenv_label{});
    if (!records) {
        return unexpected{std::move(records.error())};
    }

    // A dry run writes nothing: it reads the v2 part if there is one, and
    // with no v2 part each v1 image is pending.
    std::optional<store> s;
    if (!options.dry_run) {
        auto c = store::create_beside_v1(root);
        if (!c) {
            return unexpected{std::move(c.error())};
        }
        s = std::move(*c);
    } else if (inspect_repo(root) == repo_layout::v2) {
        auto o = store::open(root, util::sqlite::open_mode::readonly);
        if (!o) {
            return unexpected{std::move(o.error())};
        }
        s = std::move(*o);
    }

    update_v2_report report;
    for (const auto& r : *records) {
        if (!s) {
            report.pending++;
            continue;
        }
        const auto label = fmt::format("{}/{}:{}@{}%{}", r.name, r.version,
                                       r.tag, r.system, r.uarch);
        auto fail = [&](const std::string& why) {
            report.errors.push_back(fmt::format("{}: {}", label, why));
        };
        const auto sqfs = v1->uenv_paths(r.sha).squashfs;

        // The digest of the squashfs file, with no hash if possible: the
        // file is the blob of an earlier update, or filestats.json has its
        // digest. A file with the same bytes as a blob that is a different
        // file is not linked: the blob is used.
        auto stored = s->find_link(sqfs);
        if (!stored) {
            if (auto saved = read_filestats(sqfs)) {
                if (auto blob = s->blob_file(saved->digest)) {
                    stored = storage{.size = saved->size,
                                     .digest = saved->digest,
                                     .file = *blob};
                }
            }
        }
        // the file system image is not in the v2 part
        if (!stored && options.dry_run) {
            report.pending++;
            continue;
        }
        // the layer config before the link, so that an image that fails here
        // leaves nothing in the store
        auto m = v1::read_squashfs_meta(sqfs);
        if (!m) {
            fail(m.error());
            continue;
        }
        auto cfg = v1::make_layer_config(
            *m,
            v1::v1_label{.name = r.name, .version = r.version, .tag = r.tag});
        if (!cfg) {
            fail(cfg.error());
            continue;
        }
        if (!stored) {
            auto l = s->link_file(sqfs);
            if (!l) {
                fail(l.error());
                continue;
            }
            report.hashed++;
            stored = std::move(*l);
            // after the link, which sets the modification time of the file
            write_filestats(sqfs, *stored->digest);
        }
        auto objects = oci_format::make_added_objects(
            *cfg, *stored,
            {{names::system(), r.system}, {names::uarch(), r.uarch}}, false);
        if (!objects) {
            fail(objects.error());
            continue;
        }
        auto in_v2 = s->images(record_query{.id = objects->digest});
        if (!in_v2) {
            fail(in_v2.error());
            continue;
        }
        if (!in_v2->empty()) {
            report.skipped++;
            continue;
        }
        if (options.dry_run) {
            report.pending++;
            continue;
        }
        if (auto a = s->add(objects->blobs, objects->digest); !a) {
            fail(a.error());
            continue;
        }
        report.added++;
        if (log) {
            log(fmt::format("added {} as {}", label,
                            objects->digest.hex().substr(0, 16)));
        }
    }
    return report;
}

} // namespace uenv
