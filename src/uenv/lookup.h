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
#include <uenv/listing.h>
#include <uenv/name.h>
#include <uenv/record_db.h>
#include <uenv/repo_config.h>
#include <uenv/store.h>
#include <uenv/uenv.h>
#include <util/expected.h>
#include <util/sqlite.h>

namespace uenv {

// What a label asks for: an image, or a layer, and the fields that must match.
struct label_query {
    // the label has the layer marker '+': each layer can match, a layer on its
    // own or a layer that is only inside an image. Else each image can match.
    bool layer = false;
    record_query query;
    // A name that has the form of an id also matches the object with that id:
    // this query has the id, and the meta of query. The objects that match
    // either query are found.
    std::optional<record_query> by_id;
    // the label as the user gave it, for messages
    std::string text;
};

// The query of a label.
//
// A label with a name, and no version and no release, can also be an id, if
// the name has the form of one: 16 lowercase hex characters (the id), or 64
// (the hex of the digest). The label sha256:<64 hex> (the digest) is the name
// sha256 with a release, and can also be an id. The query of the id has the
// system and the uarch of the label.
//
// The system of the label is the value of the key at. With no system in the
// label, the default system is used. The system '*' matches each system.
// text is what the user gave, for the messages of a lookup.
util::expected<label_query, std::string>
query_of_label(bool layer, const uenv_label& label, const label_keys& keys,
               const std::optional<std::string>& default_system,
               std::string text);

// Parse a label as a query: [+]label, where '+' is the layer marker, for
// example +netcdf/4.9:v1@daint, or [+]id. An empty label matches each image,
// and "+" on its own each layer.
util::expected<label_query, std::string>
parse_label_query(std::string_view text, const label_keys& keys,
                  const std::optional<std::string>& default_system);

// The fields of a label that a copy changes: the fields that the label gives,
// with the system as the value of the key at, and the uarch as the value of
// the key percent. There is no default system, and the system '*' is an
// error.
util::expected<label_fields, std::string>
label_fields_of(const uenv_label& label, const label_keys& keys);

// Does the object with the label and the digest d match q? A field of q that
// is set must be equal, a key of meta that the label does not have matches
// each value, and the id of q is the digest d or its id. Each implementation
// of a listing that finds records in memory uses this.
bool matches(const record_query& q, const label_config& label,
             const oci::digest& d);

// Does the object with the label and the digest d match q? It matches if it
// is of the kind of q (a layer, if q.layer), and its label matches q.query, or
// q.by_id is set and d has the id of q.by_id. A field of a query that is set
// must be equal, and a key of meta that the label does not have matches each
// value.
bool matches(const label_query& q, bool layer, const label_config& label,
             const oci::digest& d);

// Find the one image, or the one layer, that matches q in a listing. No match,
// or more than one, is an error, which names q.text. The error of more than one
// match lists each of them with its id.
util::expected<object_record, std::string>
find_unique_record(listing& l, const label_query& q);

// The records of the store s that match q, for a listing: the images, or with
// the layer marker each layer, in the order of the store. A layer on its own
// is a building block, with its size and the time of its add. An object that
// matches q and q.by_id is listed once.
util::expected<std::vector<object_record>, std::string>
find_records(store& s, const label_query& q);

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
// one, is an error, which names q.text, what the user gave. The error of more
// than one match lists each of them with its id.
util::expected<found_object, std::string>
find_unique_object(std::vector<opened_store>& stores, const label_query& q);

} // namespace uenv
