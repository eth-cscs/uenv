// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/args.h>
#include <fmt/core.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <uenv/label_config.h>
#include <uenv/oci_format.h>
#include <uenv/record_print.h>
#include <util/color.h>
#include <util/expected.h>

namespace uenv {

using json = nlohmann::json;

namespace {

// a value that a record does not have
constexpr std::string_view missing = "-";

std::string label_string(const label_config& c) {
    return fmt::format("{}", c);
}

std::string id_string(const oci::digest& d) {
    return oci_format::id_of(d).string();
}

std::string meta_string(const label_config& c) {
    std::vector<std::string> pairs;
    for (const auto& [key, value] : c.meta) {
        pairs.push_back(fmt::format("{}={}", key, value));
    }
    return fmt::format("{}", fmt::join(pairs, ","));
}

json name_json(const std::optional<uenv::name>& name) {
    return name ? json(name->string()) : json(nullptr);
}

std::string size_string(std::uint64_t bytes) {
    if (bytes > (1u << 30)) {
        return fmt::format("{:.1f}GB", double(bytes) / (1u << 30));
    }
    if (bytes > (1u << 20)) {
        return fmt::format("{:.1f}MB", double(bytes) / (1u << 20));
    }
    return fmt::format("{}kB", (bytes + 1023) / 1024);
}

// "yyyy-mm-ddThh:mm:ssZ": the times of the database are UTC
std::string stamp_string(const uenv_date& d) {
    return fmt::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", d.year, d.month,
                       d.day, d.hour, d.minute, d.second);
}

// "yyyy-mm-dd"
std::string date_string(const uenv_date& d) {
    return fmt::format("{:04}-{:02}-{:02}", d.year, d.month, d.day);
}

std::vector<object_record::layer_t> self_of(const layer_record& l) {
    return {{.alias = l.label.name,
             .mount = l.mount,
             .digest = l.digest,
             .label = l.label}};
}

// one row of the table
struct row {
    std::string uenv, meta, id, size, date;
};

row row_of(const object_record& r) {
    return {(r.kind == object_record::kind_t::layer ? "+" : "") +
                label_string(r.label),
            meta_string(r.label), id_string(r.digest), size_string(r.size),
            r.time ? date_string(*r.time) : std::string{}};
}

// the rows, with each column as wide as its widest value
std::string table_rows(const std::vector<row>& rows, bool header, bool dates) {
    const row head{"uenv", "meta", "id", "size", "date"};
    auto width_of = [&](auto field) {
        std::size_t widest = header ? (head.*field).size() : 0;
        for (const auto& r : rows) {
            widest = std::max(widest, (r.*field).size());
        }
        return widest;
    };
    const auto wu = width_of(&row::uenv), wm = width_of(&row::meta),
               wi = width_of(&row::id), ws = width_of(&row::size);
    auto line = [&](const row& r) {
        auto text = fmt::format("{:<{}}  {:<{}}  {:<{}}  {:>{}}", r.uenv, wu,
                                r.meta, wm, r.id, wi, r.size, ws);
        if (dates) {
            text += "  " + r.date;
        }
        // no space at the end of a line: the meta of a record can be empty
        text.erase(text.find_last_not_of(' ') + 1);
        return text;
    };
    std::string out;
    if (header) {
        // the header in yellow, as v1 does: pad first, then color
        out += fmt::format("{}\n", color::yellow(line(head)));
    }
    for (const auto& r : rows) {
        out += line(r) + "\n";
    }
    return out;
}

// the keys of a template that are not meta keys
constexpr std::array<std::string_view, 11> template_fields{
    "name", "version", "release", "tag",  "id",       "digest",
    "size", "date",    "added",   "repo", "repo_path"};

// the meta keys of a template: those of the records, and system and uarch,
// with no key that has the name of one of the other keys
std::set<std::string> template_meta_keys(const std::vector<record_group>& g) {
    std::set<std::string> keys{"system", "uarch"};
    for (const auto& group : g) {
        for (const auto& r : group.records) {
            for (const auto& [key, value] : r.label.meta) {
                keys.insert(key.string());
            }
        }
    }
    for (const auto f : template_fields) {
        keys.erase(std::string{f});
    }
    return keys;
}

} // namespace

object_record object_record_of(const image_record& r) {
    std::vector<object_record::layer_t> layers;
    for (const auto& l : r.layers) {
        layers.push_back({.alias = l.alias,
                          .mount = l.mount,
                          .digest = l.layer.digest,
                          .label = l.layer.label});
    }
    return {.kind = object_record::kind_t::image,
            .digest = r.digest,
            .label = r.label,
            .size = r.size,
            .time = r.added,
            .layers = std::move(layers)};
}

object_record object_record_of(const standalone_layer& r) {
    return {.kind = object_record::kind_t::layer,
            .digest = r.layer.digest,
            .label = r.layer.label,
            .size = r.size,
            .time = r.added,
            .layers = self_of(r.layer),
            .building_block = true};
}

object_record object_record_of(const layer_record& r) {
    return {.kind = object_record::kind_t::layer,
            .digest = r.digest,
            .label = r.label,
            .size = r.squashfs_size,
            .layers = self_of(r)};
}

object_record object_record_of(const image_or_layer& object,
                               const oci::digest& d) {
    std::vector<object_record::layer_t> layers;
    for (const auto& l : object.layers()) {
        // a layer of an image that was loaded has a layer manifest
        layers.push_back({.alias = l.alias,
                          .mount = l.mount,
                          .digest = *l.layer.digest(),
                          .label = l.layer.label});
    }
    return {.kind = object.is_layer() ? object_record::kind_t::layer
                                      : object_record::kind_t::image,
            .digest = d,
            .label = object.label(),
            .layers = std::move(layers),
            .building_block = object.is_layer()};
}

json meta_json(const std::map<uenv::name, std::string>& meta) {
    json out = json::object();
    for (const auto& [key, value] : meta) {
        out[key.string()] = value;
    }
    return out;
}

json record_json(const object_record& record, record_time time) {
    json layers = json::array();
    for (const auto& layer : record.layers) {
        layers.push_back({{"alias", layer.alias.string()},
                          {"mount", layer.mount.string()},
                          {"digest", layer.digest.string()},
                          {"label", label_string(layer.label)},
                          {"meta", meta_json(layer.label.meta)}});
    }
    const bool is_image = record.kind == object_record::kind_t::image;
    json out{{"kind", is_image ? "image" : "layer"},
             {"label", label_string(record.label)},
             {"name", record.label.name.string()},
             {"version", name_json(record.label.version)},
             {"release", name_json(record.label.release)},
             {"meta", meta_json(record.label.meta)},
             {"id", id_string(record.digest)},
             {"digest", record.digest.string()},
             {"size", record.size},
             {"layers", layers}};
    if (record.time) {
        out[time == record_time::added ? "added" : "pushed"] =
            stamp_string(*record.time);
    }
    if (!is_image) {
        out["building_block"] = record.building_block;
    }
    if (record.repository) {
        out["repository"] = *record.repository;
        out["tag"] = record.tag.value_or("");
    }
    return out;
}

std::string format_table(const std::vector<record_group>& groups,
                         const table_options& options) {
    const bool dates = options.time == record_time::pushed;
    // with no header: one list, with one width for each column
    if (!options.header) {
        std::vector<row> rows;
        for (const auto& g : groups) {
            for (const auto& r : g.records) {
                rows.push_back(row_of(r));
            }
        }
        return table_rows(rows, false, dates);
    }
    std::string out;
    bool first = true;
    for (const auto& g : groups) {
        std::vector<row> rows;
        for (const auto& r : g.records) {
            rows.push_back(row_of(r));
        }
        if (!first) {
            out += "\n";
        }
        first = false;
        if (g.repo) {
            out += fmt::format("repo {}:{}\n", color::yellow(g.repo->name),
                               color::cyan(g.repo->path.string()));
        }
        out += table_rows(rows, true, dates);
    }
    return out;
}

std::string format_json(const std::vector<record_group>& groups,
                        record_time time) {
    json out = json::array();
    for (const auto& g : groups) {
        for (const auto& r : g.records) {
            auto j = record_json(r, time);
            if (g.repo) {
                j["repo"] = {{"name", g.repo->name},
                             {"path", g.repo->path.string()}};
            }
            out.push_back(std::move(j));
        }
    }
    return out.dump(2) + "\n";
}

util::expected<std::string, std::string>
format_template(const std::vector<record_group>& groups,
                std::string_view fmtstring, record_time time) {
    const auto meta_keys = template_meta_keys(groups);
    auto or_missing = [](const std::optional<uenv::name>& n) {
        return n ? n->string() : std::string{missing};
    };
    std::string out;
    for (const auto& g : groups) {
        for (const auto& r : g.records) {
            const auto release = or_missing(r.label.release);
            fmt::dynamic_format_arg_store<fmt::format_context> args;
            // the meta keys first: of two arguments with the same name, fmt
            // uses the first, so the keys must never have the name of another
            // key (template_meta_keys)
            for (const auto& key : meta_keys) {
                auto it = std::find_if(
                    r.label.meta.begin(), r.label.meta.end(),
                    [&](const auto& kv) { return kv.first.string() == key; });
                args.push_back(fmt::arg(key.c_str(), it == r.label.meta.end()
                                                         ? std::string{missing}
                                                         : it->second));
            }
            args.push_back(fmt::arg("name", r.label.name.string()));
            args.push_back(fmt::arg("version", or_missing(r.label.version)));
            args.push_back(fmt::arg("release", release));
            args.push_back(fmt::arg("tag", release));
            args.push_back(fmt::arg("id", id_string(r.digest)));
            args.push_back(fmt::arg("digest", r.digest.string()));
            args.push_back(fmt::arg("size", r.size));
            args.push_back(
                fmt::arg("date", time == record_time::pushed && r.time
                                     ? date_string(*r.time)
                                     : std::string{missing}));
            args.push_back(
                fmt::arg("added", time == record_time::added && r.time
                                      ? stamp_string(*r.time)
                                      : std::string{missing}));
            args.push_back(
                fmt::arg("repo", g.repo ? g.repo->name : std::string{missing}));
            args.push_back(fmt::arg("repo_path", g.repo
                                                     ? g.repo->path.string()
                                                     : std::string{missing}));
            try {
                out += fmt::vformat(fmtstring, args);
            } catch (const std::exception& e) {
                return util::unexpected{
                    fmt::format("--format '{}': {}", fmtstring, e.what())};
            }
            out += "\n";
        }
    }
    return out;
}

} // namespace uenv
