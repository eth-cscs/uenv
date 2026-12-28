// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <ctime>
#include <optional>
#include <string>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/types.h>
#include <oci/util.h>

namespace oci {

std::string rfc3339(std::tm tm) {
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string rfc3339_now() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    return rfc3339(tm);
}

manifest make_squashfs_manifest(digest layer_digest, std::size_t layer_size,
                                std::string created) {
    manifest m;
    m.artifact_type = std::string{artifact_type_squashfs};
    m.annotations[std::string{annotation_created}] = std::move(created);
    m.layers.push_back(descriptor{
        .media_type = std::string{media_type_layer_tar},
        .digest = layer_digest,
        .size = layer_size,
        .annotations = {{std::string{annotation_title}, "store.squashfs"}}});
    return m;
}

descriptor empty_config_descriptor() {
    return descriptor{
        .media_type = std::string{media_type_empty},
        .digest = digest::sha256(util::sha256::parse(empty_config_hex).value()),
        .size = empty_config_body.size(),
        .artifact_type = std::nullopt,
        .data = std::string{empty_config_data}};
}

namespace {

// the value of the annotation key of d, if d has it
std::optional<std::string> annotation(const descriptor& d,
                                      std::string_view key) {
    if (auto it = d.annotations.find(std::string{key});
        it != d.annotations.end()) {
        return it->second;
    }
    return std::nullopt;
}

} // namespace

const descriptor* manifest::find_layer_by_title(std::string_view title) const {
    for (const auto& l : layers) {
        if (annotation(l, annotation_title) == title) {
            return &l;
        }
    }
    return nullptr;
}

const descriptor* manifest::find_unpack_layer() const {
    for (const auto& l : layers) {
        if (annotation(l, annotation_unpack) == "true") {
            return &l;
        }
    }
    return nullptr;
}

//
// serialization
//

namespace {

nlohmann::ordered_json
annotations_json(const std::map<std::string, std::string>& annotations) {
    nlohmann::ordered_json j;
    // std::map iterates in sorted key order, matching oras.
    for (const auto& [k, v] : annotations) {
        j[k] = v;
    }
    return j;
}

nlohmann::ordered_json descriptor_json(const descriptor& d) {
    nlohmann::ordered_json j;
    j["mediaType"] = d.media_type;
    j["digest"] = d.digest.string();
    j["size"] = d.size;
    if (d.artifact_type) {
        j["artifactType"] = *d.artifact_type;
    }
    if (d.data) {
        j["data"] = *d.data;
    }
    if (!d.annotations.empty()) {
        j["annotations"] = annotations_json(d.annotations);
    }
    return j;
}

} // namespace

nlohmann::ordered_json to_json(const manifest& m) {
    nlohmann::ordered_json j;
    j["schemaVersion"] = 2;
    j["mediaType"] = m.media_type;
    if (!m.artifact_type.empty()) {
        j["artifactType"] = m.artifact_type;
    }
    j["config"] = descriptor_json(m.config);

    auto layers = nlohmann::ordered_json::array();
    for (const auto& l : m.layers) {
        layers.push_back(descriptor_json(l));
    }
    j["layers"] = std::move(layers);

    if (m.subject) {
        j["subject"] = descriptor_json(*m.subject);
    }
    if (!m.annotations.empty()) {
        j["annotations"] = annotations_json(m.annotations);
    }
    return j;
}

nlohmann::ordered_json to_json(const image_index& i) {
    nlohmann::ordered_json j;
    j["schemaVersion"] = 2;
    j["mediaType"] = i.media_type;
    if (!i.artifact_type.empty()) {
        j["artifactType"] = i.artifact_type;
    }
    auto manifests = nlohmann::ordered_json::array();
    for (const auto& d : i.manifests) {
        manifests.push_back(descriptor_json(d));
    }
    j["manifests"] = std::move(manifests);
    if (!i.annotations.empty()) {
        j["annotations"] = annotations_json(i.annotations);
    }
    return j;
}

std::string serialize_manifest(const manifest& m) {
    return to_json(m).dump();
}

std::string serialize_index(const std::vector<descriptor>& manifests) {
    return to_json(image_index{.manifests = manifests}).dump();
}

//
// parsing
//

util::expected<manifest, std::string> parse_manifest(std::string_view body) {
    auto j = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        return util::unexpected{"could not parse manifest JSON"};
    }

    manifest m;
    m.media_type = detail::json_string_or(j, "mediaType",
                                          std::string{media_type_manifest});
    m.artifact_type = detail::json_string_or(j, "artifactType", {});

    // reject multi-arch image indexes / manifest lists: they carry a
    // `manifests` array of per-platform descriptors instead of `layers`, so
    // treating one as an image manifest would silently yield an empty layer
    // set. uenv only ever deals with single-platform artifacts.
    if (m.media_type == media_type_index ||
        m.media_type ==
            "application/vnd.docker.distribution.manifest.list.v2+json" ||
        j.contains("manifests")) {
        return util::unexpected{
            "multi-arch image indexes (manifest lists) are not supported"};
    }

    if (auto c = j.find("config"); c != j.end() && c->is_object()) {
        auto d = detail::parse_descriptor(*c);
        if (!d) {
            return util::unexpected{
                fmt::format("invalid config descriptor: {}", d.error())};
        }
        m.config = *d;
    }

    if (auto ls = j.find("layers"); ls != j.end() && ls->is_array()) {
        for (const auto& l : *ls) {
            if (!l.is_object()) {
                return util::unexpected{
                    "manifest layer entry is not a JSON object"};
            }
            auto d = detail::parse_descriptor(l);
            if (!d) {
                return util::unexpected{
                    fmt::format("invalid layer descriptor: {}", d.error())};
            }
            m.layers.push_back(std::move(*d));
        }
    }

    if (auto s = j.find("subject"); s != j.end() && s->is_object()) {
        auto d = detail::parse_descriptor(*s);
        if (!d) {
            return util::unexpected{
                fmt::format("invalid subject descriptor: {}", d.error())};
        }
        m.subject = *d;
    }

    m.annotations = detail::parse_annotations(j);
    return m;
}

util::expected<image_index, std::string> parse_index(std::string_view body) {
    auto j = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        return util::unexpected{"could not parse image index JSON"};
    }

    image_index i;
    i.media_type =
        detail::json_string_or(j, "mediaType", std::string{media_type_index});
    i.artifact_type = detail::json_string_or(j, "artifactType", {});

    // an image manifest has a `layers` array instead of `manifests`
    if (i.media_type == media_type_manifest || j.contains("layers")) {
        return util::unexpected{"an image manifest is not an image index"};
    }

    if (auto ms = j.find("manifests"); ms != j.end() && ms->is_array()) {
        for (const auto& m : *ms) {
            if (!m.is_object()) {
                return util::unexpected{
                    "image index manifest entry is not a JSON object"};
            }
            auto d = detail::parse_descriptor(m);
            if (!d) {
                return util::unexpected{
                    fmt::format("invalid manifest descriptor: {}", d.error())};
            }
            i.manifests.push_back(std::move(*d));
        }
    }

    i.annotations = detail::parse_annotations(j);
    return i;
}

} // namespace oci
