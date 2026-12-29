// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <fmt/core.h>
#include <fmt/std.h>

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
#include <util/sqlite.h>

namespace uenv {

namespace fs = std::filesystem;
using util::unexpected;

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

        // a squashfs file that no update linked is not in the v2 part
        auto stored = s->find_link(sqfs);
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
