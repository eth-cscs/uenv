// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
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

// a field of a label: the label parser reads each field with the grammar of
// a name
util::expected<std::optional<uenv::name>, std::string>
label_field(const std::optional<std::string>& text, std::string_view what) {
    if (!text) {
        return std::nullopt;
    }
    auto n = uenv::name::parse(*text);
    if (!n) {
        return unexpected{fmt::format("the {} {}", what, n.error().message())};
    }
    return *n;
}

// The one object of found, or the error of no match or of more than one,
// which names text. Each object has a digest and a label.
template <typename T>
util::expected<T, std::string> the_one(std::vector<T> found, bool layer,
                                       std::string_view text) {
    const auto* kind = layer ? "layer" : "image";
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
    return std::move(found.front());
}

} // namespace

bool matches(const record_query& q, const label_config& label,
             const oci::digest& d) {
    if (q.name &&
        !(q.partial_name ? label.name.string().starts_with(q.name->string())
                         : label.name == *q.name)) {
        return false;
    }
    if (q.version && label.version != q.version) {
        return false;
    }
    if (q.release && label.release != q.release) {
        return false;
    }
    for (const auto& [key, value] : q.meta) {
        // a label that does not have a key matches each value of the key
        if (auto it = label.meta.find(key);
            it != label.meta.end() && it->second != value) {
            return false;
        }
    }
    if (q.id) {
        if (const auto* digest = std::get_if<oci::digest>(&*q.id)) {
            return d == *digest;
        }
        return oci_format::id_of(d) == std::get<util::uenv_id>(*q.id);
    }
    return true;
}

util::expected<label_query, std::string>
query_of_label(bool layer, const uenv_label& label, const label_keys& keys,
               const std::optional<std::string>& default_system,
               std::string text) {
    label_query q{.layer = layer, .text = std::move(text)};
    for (auto [text, value, what] :
         {std::tuple{&label.name, &q.query.name, "name"},
          std::tuple{&label.version, &q.query.version, "version"},
          std::tuple{&label.tag, &q.query.release, "release"}}) {
        auto n = label_field(*text, what);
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
    auto q = query_of_label(marked->layer, marked->label, keys, default_system,
                            std::string{text});
    if (!q) {
        return unexpected{
            fmt::format("invalid label '{}': {}", text, q.error())};
    }
    return q;
}

util::expected<label_fields, std::string>
label_fields_of(const uenv_label& label, const label_keys& keys) {
    label_fields f;
    for (auto [text, value, what] :
         {std::tuple{&label.name, &f.name, "name"},
          std::tuple{&label.version, &f.version, "version"},
          std::tuple{&label.tag, &f.release, "release"}}) {
        auto n = label_field(*text, what);
        if (!n) {
            return unexpected{std::move(n.error())};
        }
        *value = std::move(*n);
    }
    if (label.system) {
        if (*label.system == "*") {
            return unexpected{
                std::string{"the system '*' matches each system: give one"}};
        }
        f.meta[keys.at] = *label.system;
    }
    if (label.uarch) {
        f.meta[keys.percent] = *label.uarch;
    }
    return f;
}

bool matches(const label_query& q, bool layer, const label_config& label,
             const oci::digest& d) {
    if (layer != q.layer) {
        return false;
    }
    return matches(q.query, label, d) ||
           (q.by_id && matches(*q.by_id, label, d));
}

util::expected<object_record, std::string>
find_unique_record(listing& l, const label_query& q) {
    const auto kind =
        q.layer ? object_record::kind_t::layer : object_record::kind_t::image;
    std::vector<object_record> found;
    std::set<oci::digest> digests;
    std::vector<const record_query*> queries{&q.query};
    if (q.by_id) {
        queries.push_back(&*q.by_id);
    }
    for (const auto* query : queries) {
        auto r = l.find(*query);
        if (!r) {
            return unexpected{std::move(r.error())};
        }
        for (auto& rec : *r) {
            if (rec.kind == kind && digests.insert(rec.digest).second) {
                found.push_back(std::move(rec));
            }
        }
    }
    return the_one(std::move(found), q.layer, q.text);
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

util::expected<std::vector<object_record>, std::string>
find_records(store& s, const label_query& q) {
    std::vector<object_record> out;
    std::set<oci::digest> digests;
    std::vector<const record_query*> queries{&q.query};
    if (q.by_id) {
        queries.push_back(&*q.by_id);
    }
    for (const auto* query : queries) {
        if (q.layer) {
            // a layer on its own has the size and the time of its add
            auto standalone = s.standalone_layers(*query);
            if (!standalone) {
                return unexpected{std::move(standalone.error())};
            }
            std::map<oci::digest, object_record> blocks;
            for (const auto& l : *standalone) {
                blocks.emplace(l.layer.digest, object_record_of(l));
            }
            auto layers = s.layers(*query);
            if (!layers) {
                return unexpected{std::move(layers.error())};
            }
            for (const auto& l : *layers) {
                if (digests.insert(l.digest).second) {
                    auto b = blocks.find(l.digest);
                    out.push_back(b != blocks.end() ? std::move(b->second)
                                                    : object_record_of(l));
                }
            }
        } else {
            auto images = s.images(*query);
            if (!images) {
                return unexpected{std::move(images.error())};
            }
            for (const auto& img : *images) {
                if (digests.insert(img.digest).second) {
                    out.push_back(object_record_of(img));
                }
            }
        }
    }
    return out;
}

util::expected<found_object, std::string>
find_unique_object(std::vector<opened_store>& stores, const label_query& q) {
    std::vector<found_object> found;
    std::set<oci::digest> digests;
    auto add = [&](std::size_t i, const oci::digest& d,
                   const label_config& label) {
        if (digests.insert(d).second) {
            found.push_back({.store_index = i, .digest = d, .label = label});
        }
    };
    std::vector<const record_query*> queries{&q.query};
    if (q.by_id) {
        queries.push_back(&*q.by_id);
    }
    for (std::size_t i = 0; i < stores.size(); ++i) {
        auto& s = stores[i].s;
        for (const auto* query : queries) {
            if (q.layer) {
                auto r = s.layers(*query);
                if (!r) {
                    return unexpected{std::move(r.error())};
                }
                for (const auto& l : *r) {
                    add(i, l.digest, l.label);
                }
            } else {
                auto r = s.images(*query);
                if (!r) {
                    return unexpected{std::move(r.error())};
                }
                for (const auto& img : *r) {
                    add(i, img.digest, img.label);
                }
            }
        }
    }
    return the_one(std::move(found), q.layer, q.text);
}

} // namespace uenv
