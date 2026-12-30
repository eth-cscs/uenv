// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// The output of `uenv image ls` and `uenv image find`: a list of records as a
// table, as JSON, or as a line for each record from a template. Each function
// returns the text, one line for each "\n", and the caller prints it.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <oci/digest.h>
#include <uenv/image.h>
#include <uenv/label_config.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/record_db.h>
#include <uenv/repo_config.h>
#include <uenv/uenv.h>
#include <util/expected.h>

namespace uenv {

// the time of a record: in a local repository the time of the add (not
// shown in the table), in a registry the time of the push
enum class record_time { added, pushed };

// An image or a layer, as the output shows it. It is made from a record of a
// repository or of a registry.
struct object_record {
    enum class kind_t { image, layer };
    // a layer of an image, or the layer itself
    struct layer_t {
        uenv::name alias;
        mount_point mount;
        oci::digest digest;
        label_config label;
    };

    kind_t kind = kind_t::image;
    // the digest of the index of an image, or of the layer manifest of a layer
    oci::digest digest;
    label_config label;
    std::uint64_t size = 0;
    // the time of the add or of the push: absent for a layer that is only a
    // part of images
    std::optional<uenv_date> time;
    // the layers of an image, or the layer itself
    std::vector<layer_t> layers;
    // a layer: true if it is on its own (a building block)
    bool building_block = false;
    // a registry: where the object is
    std::optional<std::string> repository;
    std::optional<std::string> tag;
};

// the records of a repository, as the output shows them
object_record object_record_of(const image_record& r);
object_record object_record_of(const standalone_layer& r);
// a layer that is only a part of images
object_record object_record_of(const layer_record& r);
// an image, or a layer on its own (a building block), whose index or layer
// manifest has the digest d: the size, the time, the repository and the tag
// are not set
object_record object_record_of(const image_or_layer& object,
                               const oci::digest& d);

// the records of one repository, or of a registry (no repository)
struct record_group {
    std::optional<repo_description> repo;
    std::vector<object_record> records;
};

struct table_options {
    // the heading of each repository, and the column header
    bool header = true;
    record_time time = record_time::added;
};

// a size for people: kB, MB or GB, as the column size shows it
std::string size_string(std::uint64_t bytes);

// the columns uenv, meta, id and size, and for a registry the date of the
// push. With a header, each group with a repository has the heading
// "repo <name>:<path>"; with no header the output is one list.
std::string format_table(const std::vector<record_group>& groups,
                         const table_options& options);

// a JSON array of the records. A record of a repository has the field
// "repo": {"name": ..., "path": ...}.
std::string format_json(const std::vector<record_group>& groups,
                        record_time time);

// A line for each record, from the template fmtstring: a format string of
// fmt with named arguments, for example "{name}/{version}:{tag}@{system}".
//
// The keys are name, version, release (tag is the same key), id, digest,
// size, date (the date of a push), added (the time of an add), repo and
// repo_path, and each meta key of the records by its name, for example
// {system} and {uarch}. A value that a record does not have is "-": thus each
// line has the same number of fields. {system} and {uarch} are keys also when
// no record has them. A meta key with the name of one of the other keys can
// not be used in a template: the other key is used. A key that is not known,
// or a template that fmt can not read, is an error.
util::expected<std::string, std::string>
format_template(const std::vector<record_group>& groups,
                std::string_view fmtstring, record_time time);

// the JSON of one record, and of the meta of a config
nlohmann::json record_json(const object_record& record, record_time time);
nlohmann::json meta_json(const std::map<uenv::name, std::string>& meta);

} // namespace uenv
