// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// The objects that uenv stores and pushes, as OCI objects: the media types,
// the encoding, and the configs of a layer and of an image. The OCI types
// themselves (descriptor, manifest, index, blob) are in src/oci.

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include <oci/types.h>
#include <uenv/layer.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>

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

// The config of an image: the shared fields, and the image views.
//
// Make one with make(), which checks the rules that cross the fields. The
// includes of the views name layers of the image, which the config does not
// know: composed_image checks them.
struct image_config {
    // an image config, if default_view is one of views
    static util::expected<image_config, std::string>
    make(config shared, std::map<uenv::name, image_view> views,
         std::optional<uenv::name> default_view);

    config shared;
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
// new media type.
util::expected<layer_config, std::string>
parse_layer_config(std::string_view body);
util::expected<image_config, std::string>
parse_image_config(std::string_view body);

} // namespace uenv::oci_format
