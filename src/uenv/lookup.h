// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <oci/digest.h>
#include <uenv/label_config.h>
#include <uenv/name.h>
#include <uenv/record_db.h>
#include <uenv/repo_config.h>
#include <uenv/store.h>
#include <uenv/uenv.h>
#include <util/expected.h>
#include <util/sqlite.h>

namespace uenv {

// The meta keys that the '@' and the '%' of a label stand for: in
// prgenv-gnu/25.6:v1@daint%gh200, daint is the value of the key at, and gh200
// the value of the key percent.
struct label_keys {
    uenv::name at = names::system();
    uenv::name percent = names::uarch();
};

// What a label asks for: an image, or a layer, and the fields that must match.
struct label_query {
    // the label has the layer marker '+': each layer can match, a layer on its
    // own or a layer that is only inside an image. Else each image can match.
    bool layer = false;
    record_query query;
};

// The query of a label.
//
// A label that is only a name is an id if the name has the form of one: 16
// lowercase hex characters (the id), 64 (the hex of the digest), or
// sha256:<64 hex> (the digest). The label of an id has no other field.
//
// The system of the label is the value of the key at. With no system in the
// label, the default system is used. The system '*' matches each system.
util::expected<label_query, std::string>
query_of_label(bool layer, const uenv_label& label, const label_keys& keys,
               const std::optional<std::string>& default_system);

// Parse a label as a query: [+]label, where '+' is the layer marker, for
// example +netcdf/4.9:v1@daint, or [+]id. An empty label matches each image,
// and "+" on its own each layer.
util::expected<label_query, std::string>
parse_label_query(std::string_view text, const label_keys& keys,
                  const std::optional<std::string>& default_system);

// A repository of the configuration, open to read.
struct opened_store {
    repo_description repo;
    store s;
};

// Open the repositories, in order of priority. A repository that has only a
// v1 part, which the user can not write, is skipped with a warning: the user
// can not convert it. Each other repository that can not be opened is an
// error.
util::expected<std::vector<opened_store>, std::string>
open_stores(const repo_list& repos);

// An image or a layer that a lookup found.
struct found_object {
    // the store where it was found: an index into the stores of the lookup
    std::size_t store_index;
    oci::digest digest;
    label_config label;
};

// Find the one image, or the one layer, that matches q in the stores. An
// object in more than one store is found in the first. No match, or more than
// one, is an error, which names text, what the user gave. The error of more
// than one match lists each of them with its id.
util::expected<found_object, std::string>
find_unique(std::vector<opened_store>& stores, const label_query& q,
            std::string_view text);

} // namespace uenv
