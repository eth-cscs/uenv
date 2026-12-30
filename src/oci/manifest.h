// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <oci/digest.h>
#include <oci/types.h>
#include <util/expected.h>

namespace oci {

//
// media types + the canonical empty config
//

// oras-style artifact manifests carry an "empty" JSON config object. This is
// the well-known descriptor for the two-byte body "{}".
inline constexpr std::string_view media_type_empty =
    "application/vnd.oci.empty.v1+json";
inline constexpr std::string_view empty_config_body = "{}";
// the sha-256 of "{}" and its base64 encoding.
inline constexpr std::string_view empty_config_hex =
    "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a";
inline constexpr std::string_view empty_config_data = "e30=";

// the annotation of an entry of the index.json of an OCI image layout that
// gives its tag
inline constexpr std::string_view annotation_ref_name =
    "org.opencontainers.image.ref.name";

// the canonical empty-config descriptor (inline "{}" with base64 `data`).
descriptor empty_config_descriptor();

//
// manifest model
//

// A full OCI image manifest (application/vnd.oci.image.manifest.v1+json). This
// is both the input to serialize_manifest (write) and the result of
// parse_manifest (read). New instances default to the empty config, since that
// is what every artifact uenv writes uses. Each layer is a blob descriptor,
// with its annotations.
struct manifest {
    std::string media_type = std::string{media_type_manifest};
    std::string artifact_type;
    descriptor config = empty_config_descriptor();
    std::vector<descriptor> layers;
    std::optional<descriptor> subject;
    std::map<std::string, std::string> annotations;
};

// An OCI image index (application/vnd.oci.image.index.v1+json): a list of
// descriptors of manifests. This is both the input to to_json (write) and the
// result of parse_index (read).
struct image_index {
    std::string media_type = std::string{media_type_index};
    std::string artifact_type;
    std::vector<descriptor> manifests;
    std::map<std::string, std::string> annotations;
};

// The JSON of a manifest or an index, with the keys in the order of the OCI
// image specification, which is the order of oras: schemaVersion, mediaType,
// artifactType, then config, layers and subject (a manifest) or manifests (an
// index), then annotations. An empty artifactType or annotations is left out.
// dump() of the result is the compact form that oras writes, and util::jcs()
// of it is the canonical form.
nlohmann::ordered_json to_json(const manifest& m);
nlohmann::ordered_json to_json(const image_index& i);

// Serialize `m` to a compact OCI image-manifest JSON document, byte-for-byte in
// the same shape oras produces: to_json(m).dump().
std::string serialize_manifest(const manifest& m);

// Parse an OCI image-manifest JSON document. Fails if the JSON is malformed,
// if it is an image index, or if a descriptor digest is invalid.
util::expected<manifest, std::string> parse_manifest(std::string_view body);

// Parse an OCI image-index JSON document. Fails if the JSON is malformed, if
// it is an image manifest, or if a descriptor digest is invalid.
util::expected<image_index, std::string> parse_index(std::string_view body);

} // namespace oci
