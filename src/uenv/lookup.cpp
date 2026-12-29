// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <spdlog/spdlog.h>

#include <oci/digest.h>
#include <uenv/lookup.h>
#include <uenv/name.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/record_db.h>
#include <uenv/repo_config.h>
#include <uenv/store.h>
#include <uenv/uenv.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/sqlite.h>

namespace uenv {

using util::unexpected;

namespace {

using object_id = std::variant<oci::digest, util::uenv_id>;

// the id of a label that has the form of one, else nothing
std::optional<object_id> id_of_label(const uenv_label& label) {
    if (!label.name || label.version) {
        return std::nullopt;
    }
    // the label parser reads sha256:<hex> as the name sha256 and a tag
    if (label.tag) {
        if (*label.name != "sha256") {
            return std::nullopt;
        }
        if (auto d = oci::digest::parse("sha256:" + *label.tag)) {
            return *d;
        }
        return std::nullopt;
    }
    if (auto id = util::uenv_id::parse(*label.name)) {
        return *id;
    }
    if (auto hex = util::sha256::parse(*label.name)) {
        if (auto d = oci::digest::parse("sha256:" + hex->string())) {
            return *d;
        }
    }
    return std::nullopt;
}

} // namespace

util::expected<label_query, std::string>
query_of_label(bool layer, const uenv_label& label, const label_keys& keys,
               const std::optional<std::string>& default_system) {
    // the label parser reads each field with the grammar of a name
    auto field = [](const std::optional<std::string>& text,
                    std::string_view what)
        -> util::expected<std::optional<uenv::name>, std::string> {
        if (!text) {
            return std::nullopt;
        }
        auto n = uenv::name::parse(*text);
        if (!n) {
            return unexpected{
                fmt::format("the {} {}", what, n.error().message())};
        }
        return *n;
    };
    label_query q{.layer = layer};
    for (auto [text, value, what] :
         {std::tuple{&label.name, &q.query.name, "name"},
          std::tuple{&label.version, &q.query.version, "version"},
          std::tuple{&label.tag, &q.query.release, "release"}}) {
        auto n = field(*text, what);
        if (!n) {
            return unexpected{std::move(n.error())};
        }
        *value = std::move(*n);
    }
    const auto& system = label.system ? label.system : default_system;
    if (system && *system != "*") {
        q.query.meta[keys.at] = *system;
    }
    if (label.uarch) {
        q.query.meta[keys.percent] = *label.uarch;
    }
    if (auto id = id_of_label(label)) {
        q.by_id = record_query{.meta = q.query.meta, .id = *id};
    }
    return q;
}

util::expected<label_query, std::string>
parse_label_query(std::string_view text, const label_keys& keys,
                  const std::optional<std::string>& default_system) {
    auto marked = parse_marked_label(text);
    if (!marked) {
        return unexpected{fmt::format("invalid label '{}': {}", text,
                                      marked.error().message())};
    }
    auto q = query_of_label(marked->layer, marked->label, keys, default_system);
    if (!q) {
        return unexpected{
            fmt::format("invalid label '{}': {}", text, q.error())};
    }
    return q;
}

util::expected<std::vector<opened_store>, std::string>
open_stores(const repo_list& repos) {
    std::vector<opened_store> out;
    for (const auto& r : repos) {
        if (inspect_repo(r.path) == repo_layout::v1_only &&
            util::file_access_level(r.path) != util::file_level::readwrite) {
            spdlog::warn(
                "the repository {0} is out of date, and you can not write to "
                "it: it is skipped. Its owner can update it with `uenv repo "
                "update {0}`",
                r.path.string());
            continue;
        }
        auto s = store::open(r.path, util::sqlite::open_mode::readonly);
        if (!s) {
            return unexpected{std::move(s.error())};
        }
        out.push_back({.repo = r, .s = std::move(*s)});
    }
    return out;
}

util::expected<found_object, std::string>
find_unique_object(std::vector<opened_store>& stores, const label_query& q,
                   std::string_view text) {
    std::vector<found_object> found;
    std::set<std::string> digests;
    auto add = [&](std::size_t i, const oci::digest& d,
                   const label_config& label) {
        if (digests.insert(d.string()).second) {
            found.push_back({.store_index = i, .digest = d, .label = label});
        }
    };
    std::vector<const record_query*> queries{&q.query};
    if (q.by_id) {
        queries.push_back(&*q.by_id);
    }
    for (std::size_t i = 0; i < stores.size(); ++i) {
        auto& db = stores[i].s.records();
        for (const auto* query : queries) {
            if (q.layer) {
                auto r = db.layers(*query);
                if (!r) {
                    return unexpected{std::move(r.error())};
                }
                for (const auto& l : *r) {
                    add(i, l.digest, l.label);
                }
            } else {
                auto r = db.images(*query);
                if (!r) {
                    return unexpected{std::move(r.error())};
                }
                for (const auto& img : *r) {
                    add(i, img.digest, img.label);
                }
            }
        }
    }
    const auto* kind = q.layer ? "layer" : "image";
    if (found.empty()) {
        return unexpected{fmt::format("no {} matches '{}'", kind, text)};
    }
    if (found.size() > 1u) {
        std::vector<std::string> lines;
        for (const auto& f : found) {
            std::vector<std::string> meta;
            for (const auto& [k, v] : f.label.meta) {
                meta.push_back(fmt::format("{}={}", k, v));
            }
            lines.push_back(fmt::format("  {} {} id={}", f.label,
                                        fmt::join(meta, ","),
                                        oci_format::id_of(f.digest)));
        }
        return unexpected{
            fmt::format("'{}' matches more than one {}: give the id\n{}", text,
                        kind, fmt::join(lines, "\n"))};
    }
    return found.front();
}

} // namespace uenv
