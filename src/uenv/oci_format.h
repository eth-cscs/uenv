// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// The objects that uenv stores and pushes, as OCI objects: the media types,
// the encoding, the configs of a layer and of an image, the layer manifest, the
// wrapper manifest and the index, the objects of a layer or an image, how to
// load them, and their tags. The OCI types themselves (descriptor, manifest,
// index, blob, tag) are in src/oci.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <oci/manifest.h>
#include <oci/tag.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/label_config.h>
#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/sha.h>

namespace uenv::oci_format {

//
// media types
//

// the file system image of a layer
inline constexpr std::string_view media_type_squashfs =
    "application/vnd.uenv.squashfs.v1";
inline constexpr std::string_view media_type_layer_config =
    "application/vnd.uenv.layer-config.v1+json";
inline constexpr std::string_view media_type_image_config =
    "application/vnd.uenv.image-config.v1+json";
// the artifact type of a layer manifest
inline constexpr std::string_view artifact_type_layer =
    "application/vnd.uenv.layer.v1";
// the artifact type of the wrapper manifest of an image
inline constexpr std::string_view artifact_type_wrapper =
    "application/vnd.uenv.image-config.v1";
// the artifact type of the index of an image
inline constexpr std::string_view artifact_type_image =
    "application/vnd.uenv.image.v1";

// the annotations of a layer entry of an index: the alias and the image mount
// point of the layer
inline constexpr std::string_view annotation_alias = "vnd.uenv.layer";
inline constexpr std::string_view annotation_mount = "vnd.uenv.mount";

// Check that the media type found is the media type expected. The media types
// of uenv have the form application/vnd.uenv.<type>.v<N>[+json]: when found is
// the same type with a different version, the message says which versions
// they are, so that a user knows that a later uenv can read the object.
util::expected<void, std::string> check_media_type(std::string_view found,
                                                   std::string_view expected);

//
// the encoding
//

// The canonical encoding of a JSON value (RFC 8785, JCS), as a blob. Each
// object that uenv makes is encoded this way, so that the same object always
// has the same digest.
util::expected<oci::blob, std::string> encode(const nlohmann::json& j);
util::expected<oci::blob, std::string> encode(const oci::manifest& m);
util::expected<oci::blob, std::string> encode(const oci::image_index& i);

//
// the environment grammar
//

// The patch of a view, in the grammar of the "values" of a v1 env.json:
// {"list": {VAR: [{"op": ..., "value": [...]}]}, "scalar": {VAR: value}}. A
// list holds the updates of a prefix path, in order, and a scalar value of
// null unsets the variable. A patch with no updates is {}.
nlohmann::json env_to_json(const envvars::patch& p);

// The reader is strict: each variable has a name [A-Za-z_][A-Za-z0-9_]*, each
// update has an "op" (set, prepend, append or unset) and a "value" that is a
// list of strings, and no variable is both in list and in scalar. Unknown
// fields are ignored.
util::expected<envvars::patch, std::string>
env_from_json(const nlohmann::json& j);

//
// the configs
//

// The config of an image: its label, its description, and the image views.
//
// Make one with make(), which checks the rules that cross the fields. The
// includes of the views name layers of the image, which the config does not
// know: composed_image checks them.
struct image_config {
    // an image config, if default_view is one of views
    static util::expected<image_config, std::string>
    make(label_config label, std::string description,
         std::map<uenv::name, image_view> views,
         std::optional<uenv::name> default_view);

    label_config label;
    // for people: empty means absent, and the stored form omits it
    std::string description;
    std::map<uenv::name, image_view> views;
    std::optional<uenv::name> default_view;
};

// The JSON of a config. A stored config has a version and a release, so a
// config without them is an error.
util::expected<nlohmann::json, std::string> to_json(const layer_config& c);
util::expected<nlohmann::json, std::string> to_json(const image_config& c);

// The readers are strict about the fields that they know: each required field
// is present, each field has its type, and each name has the grammar of a name
// in a label. Unknown fields are ignored, so that a new field does not need a
// new media type. Thus a config that is read is a reading of the object, not a
// copy of it: see "the objects of a layer or an image".
util::expected<layer_config, std::string>
parse_layer_config(std::string_view body);
util::expected<image_config, std::string>
parse_image_config(std::string_view body);

//
// the manifests and the index
//

// A layer manifest: an OCI image manifest with the layer config as its config,
// and the file system image as its one layer.
struct layer_manifest {
    oci::descriptor config;
    oci::descriptor squashfs;
};

// The wrapper manifest of an image: an OCI image manifest with the image config
// as its config. OCI requires one layer, so its layer is the empty descriptor.
struct wrapper_manifest {
    oci::descriptor config;
};

// A layer entry of the index of an image: the layer manifest, and the alias
// and the mount point of the layer in the image.
struct index_entry {
    oci::descriptor manifest;
    uenv::name alias;
    mount_point mount;
};

// The entries of the index of an image: the wrapper manifest first, then the
// layer manifests. Layers with the same mount point are an overlay stack, in
// the order of the entries, from the bottom to the top.
struct image_entries {
    oci::descriptor wrapper;
    std::vector<index_entry> layers;
};

// The descriptors of the manifests, for the entries of an index.
oci::descriptor layer_descriptor(const oci::blob& layer_manifest);
oci::descriptor wrapper_descriptor(const oci::blob& wrapper_manifest);

oci::manifest make_layer_manifest(const oci::blob& layer_config,
                                  const oci::digest& squashfs,
                                  std::uint64_t squashfs_size);
oci::manifest make_wrapper_manifest(const oci::blob& image_config);

// The index of an image. The layer entries are sorted by mount point, with a
// stable sort, so that the same image always has the same index. Each layer
// entry has the media type, the digest and the size of its manifest, and the
// alias and the mount point as annotations: other fields of the manifest
// descriptor are not written. An image has at least one layer.
util::expected<oci::image_index, std::string>
make_index(const oci::descriptor& wrapper, std::vector<index_entry> layers);

// The readers check what uenv needs: the OCI media type of the manifest or the
// index, its artifact type, and the media type of each config and each layer.
// They are strict about the form of an index: the wrapper is the first entry
// and the only wrapper, there is at least one layer entry, each layer entry has
// an alias and a mount point, and no entry is an index. They keep the order of
// the entries.
util::expected<layer_manifest, std::string>
parse_layer_manifest(std::string_view body);
util::expected<wrapper_manifest, std::string>
parse_wrapper_manifest(std::string_view body);
util::expected<image_entries, std::string>
parse_image_index(std::string_view body);

//
// the objects of a layer or an image
//

// The functions below make the objects of a new layer or image. An object that
// was read, from the store or from a registry, is stored, pushed and copied as
// the bytes that were read: it is never made again from the model. The model is
// a reading of an object, not a copy of it. A reader ignores the fields that it
// does not know and drops an empty description, and JSON has more than one
// text for one value. Thus the objects made again from a model that was read
// can have a different digest, which is a different identity.

// The objects that uenv stores for a layer: its layer config and its layer
// manifest. The descriptor of the manifest, layer_descriptor(manifest), is the
// identity of the layer.
struct layer_objects {
    oci::blob config;
    oci::blob manifest;

    // the blobs, for store::add
    std::vector<oci::blob> blobs() const;
};

// The objects of the layer with the layer config cfg and the file system image
// store. The file system image must have a digest: a squashfs file that a user
// starts directly is not hashed, and has no objects.
util::expected<layer_objects, std::string>
make_layer_objects(const layer_config& cfg, const storage& store);

// The objects that uenv stores for an image: its image config, its wrapper
// manifest, the empty blob {} that the wrapper manifest refers to, and its
// index. The digest of the index is the identity of the image.
struct image_objects {
    oci::blob config;
    oci::blob wrapper;
    oci::blob empty;
    oci::blob index;

    // the blobs, for store::add
    std::vector<oci::blob> blobs() const;
};

// The objects of an image. Each layer of the image must have a layer manifest.
// An image that has a digest was read: its objects are the blobs that were
// read, and it is an error to make them again.
util::expected<image_objects, std::string>
make_image_objects(const composed_image& img);

// The objects of a file system image that is added to a store, and the digest
// to record: what store::add takes.
struct added_objects {
    std::vector<oci::blob> blobs;
    oci::digest digest;
};

// The objects of the file system image store, which store::put_file gives, as
// a layer with the layer config cfg. With as_layer, the objects are those of a
// layer on its own, and the digest is that of the layer manifest. Else the
// layer is promoted to an image, with image_meta added to the meta of the
// layer: the objects are those of the layer and of the image, and the digest
// is that of the index.
util::expected<added_objects, std::string>
make_added_objects(const layer_config& cfg, const storage& store,
                   const std::map<uenv::name, std::string>& image_meta,
                   bool as_layer);

//
// loading
//

// The bytes of the blob with the digest d, or why they can not be read. The
// loader checks the bytes against the digest, and against the size in the
// descriptor that refers to them: a reader does not have to.
using blob_reader =
    std::function<util::expected<std::string, std::string>(const oci::digest&)>;

// The local file of the file system image with the digest d, if there is one.
using file_locator =
    std::function<std::optional<std::filesystem::path>(const oci::digest&)>;

// An image or a layer on its own, as it was loaded, and the descriptor of each
// blob that it refers to.
struct loaded_object {
    image_or_layer object;
    // each blob once, the index or the layer manifest first: the media type,
    // the digest and the size, not the content. The file system images are in
    // the list, but they are not read.
    std::vector<oci::descriptor> descriptors;
    // the blobs of the layers, each once, in the order of descriptors: the
    // layer manifests, the layer configs and the file system images. For a
    // layer, these are all of its blobs. For an image, its index, wrapper
    // manifest, image config and empty blob are not in the list: an image
    // with the same layers and a different label shares only these.
    std::vector<oci::descriptor> layer_descriptors;
};

// Load the image whose index, or the layer whose layer manifest, has the
// digest d. The layer manifests, the configs and the wrapper manifest are read
// with read, and checked with the readers above. The file of each file system
// image is the one that locate gives.
util::expected<loaded_object, std::string>
load_object(const oci::digest& d, const blob_reader& read,
            const file_locator& locate);

//
// tags
//

// The id of an image or a layer: the first 16 hex characters of the digest of
// its index or its layer manifest.
util::uenv_id id_of(const oci::digest& d);

// The tag of an image or a layer with the label c and the digest d:
// "<version>-<release>-<id>". The readable part is shortened, so that the tag
// has at most 128 characters. A version and a release are names, so the tag
// needs no other change to be a valid OCI tag.
util::expected<oci::tag, std::string> make_tag(const label_config& c,
                                               const oci::digest& d);

} // namespace uenv::oci_format
