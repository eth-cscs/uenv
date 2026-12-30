// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// The database of a repository: a record of each image and each layer that
// the blob store holds, with the fields that a lookup needs, so that a lookup
// does not read the configs. The blob store is the source of truth: each
// value in a record is a copy of a value in a blob.

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <oci/digest.h>
#include <uenv/label_config.h>
#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/uenv.h>
#include <util/expected.h>
#include <util/sha.h>
#include <util/sqlite.h>

namespace uenv {

// A layer, as the database records it: the fields of its layer config that a
// lookup needs, and its layer manifest. The rest of the layer config, such as
// the description and the views, is read from the blob of the config.
struct layer_record {
    // the digest of the layer manifest: the identity of the layer
    oci::digest digest;
    // a stored label has a version and a release
    label_config label;
    // the build mount point
    mount_point mount;
    bool relocatable = false;
    // the file system image
    oci::digest squashfs;
    std::uint64_t squashfs_size = 0;

    friend bool operator==(const layer_record&, const layer_record&) = default;
};

// A layer of an image: its alias and its mount point in the image.
struct image_layer {
    uenv::name alias;
    mount_point mount;
    layer_record layer;

    friend bool operator==(const image_layer&, const image_layer&) = default;
};

// An image, as the database records it: the label of its image config, and its
// layers. The rest of the image config, such as the description and the
// views, is read from the blob of the config.
struct image_record {
    // the digest of the index: the identity of the image
    oci::digest digest;
    // a stored label has a version and a release
    label_config label;
    // when the image was added to the repository
    uenv_date added;
    // the size of the image, in bytes
    std::uint64_t size = 0;
    // in the order of the index: sorted by mount point, and the layers of an
    // overlay stack from the bottom to the top
    std::vector<image_layer> layers;

    friend bool operator==(const image_record&, const image_record&) = default;
};

// A layer on its own, for example a building block: a user added or pulled
// it as a layer, not as a part of an image.
struct standalone_layer {
    layer_record layer;
    // when the layer was added to the repository
    uenv_date added;
    // the size of the layer, in bytes
    std::uint64_t size = 0;

    friend bool operator==(const standalone_layer&,
                           const standalone_layer&) = default;
};

// A query on the fields of images or of layers. A label is a query. Each
// field that is set must match.
struct record_query {
    std::optional<uenv::name> name;
    std::optional<uenv::name> version;
    std::optional<uenv::name> release;
    // site keys, for example system and uarch. A record that does not have a
    // key matches each value of the key.
    std::map<uenv::name, std::string> meta;
    // the digest of the record, or its id: the first 16 hex characters of
    // the digest
    std::optional<std::variant<oci::digest, util::uenv_id>> id;
    // the name matches each name that starts with it, for example app matches
    // app and app-tools
    bool partial_name = false;
};

// The database of images and layers. The database records only images and
// layers whose blobs are all in the blob store: the caller adds a record
// after it stores the blobs, and deletes the blobs after it removes the
// record.
class record_db {
  public:
    // the layout version of the database, PRAGMA user_version
    static constexpr std::uint32_t layout_version = 2;

    // Open the database at path. With open_mode::create, a new database gets
    // the schema. A database with a different layout version is an error.
    static util::expected<record_db, std::string>
    open(const std::filesystem::path& path, util::sqlite::open_mode mode);
    // a new database in memory
    static util::expected<record_db, std::string> memory();

    // Add an image, or a layer on its own, and the digest of each blob that
    // it reaches, in one transaction. A record that is already in the
    // database is not changed.
    util::expected<void, std::string>
    add(const image_record& r, const std::vector<oci::digest>& blobs);
    util::expected<void, std::string>
    add(const standalone_layer& r, const std::vector<oci::digest>& blobs);

    // Remove the image, or the layer on its own, with the digest d, in one
    // transaction. Returns the blobs of d that no other image and no other
    // layer on its own reaches. An image that has the layer d does not change.
    util::expected<std::vector<oci::digest>, std::string>
    remove(const oci::digest& d);

    // The records that match q, sorted by name, version, release and digest.
    util::expected<std::vector<image_record>, std::string>
    images(const record_query& q);
    // each layer: a layer on its own, or a layer of an image
    util::expected<std::vector<layer_record>, std::string>
    layers(const record_query& q);
    util::expected<std::vector<standalone_layer>, std::string>
    standalone_layers(const record_query& q);
    // the images that have the layer with the digest d
    util::expected<std::vector<image_record>, std::string>
    images_with_layer(const oci::digest& d);

    // the blobs that an image or a layer on its own reaches
    util::expected<std::vector<oci::digest>, std::string>
    blobs_of(const oci::digest& d);
    // the blobs that any image or layer on its own reaches
    util::expected<std::vector<oci::digest>, std::string> all_blobs();

  private:
    record_db(util::sqlite::database db, std::string name);

    util::sqlite::database db_;
    // the file of the database, or ":memory:", for errors
    std::string name_;
};

} // namespace uenv
