// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/layer_rules.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/expected.h>

namespace uenv {

namespace {

// an image view for each view of the layer l, as in a raise: the image view
// has the name of the layer view, and includes it
std::map<uenv::name, image_view> image_views_of(const layer& l) {
    std::map<uenv::name, image_view> views;
    for (const auto& [name, _] : l.views) {
        views[name] =
            image_view{.include = {{.alias = l.label.name, .view = name}}};
    }
    return views;
}

} // namespace

composed_image::composed_image(std::optional<oci::digest> digest,
                               std::vector<named_layer> layers,
                               label_config label, std::string description,
                               std::map<uenv::name, image_view> views,
                               std::optional<uenv::name> default_view)
    : digest_(std::move(digest)), layers_(std::move(layers)),
      label_(std::move(label)), description_(std::move(description)),
      views_(std::move(views)), default_view_(std::move(default_view)) {
}

const std::optional<oci::digest>& composed_image::digest() const {
    return digest_;
}
const std::vector<named_layer>& composed_image::layers() const {
    return layers_;
}
const label_config& composed_image::label() const {
    return label_;
}
const std::string& composed_image::description() const {
    return description_;
}
const std::map<uenv::name, image_view>& composed_image::views() const {
    return views_;
}
const std::optional<uenv::name>& composed_image::default_view() const {
    return default_view_;
}

util::expected<composed_image, std::string>
composed_image::checked(std::optional<oci::digest> digest, label_config label,
                        std::string description,
                        std::vector<named_layer> layers,
                        std::map<uenv::name, image_view> views,
                        std::optional<uenv::name> default_view) {
    if (layers.empty()) {
        return util::unexpected{"an image must have at least one layer"};
    }
    auto checked = checked_layers::make(std::move(layers));

    // each check of an image always applies: the first break is the error
    if (const auto& b = checked.breaks(); !b.empty()) {
        return util::unexpected{b.front().error};
    }
    std::vector<uenv::name> defaults;
    if (default_view) {
        defaults.push_back(*default_view);
    }
    if (auto b = check_views(checked.layers(), views, defaults); !b.empty()) {
        return util::unexpected{std::move(b.front().error)};
    }

    return composed_image(std::move(digest), std::move(checked).take(),
                          std::move(label), std::move(description),
                          std::move(views), std::move(default_view));
}

util::expected<composed_image, std::string>
make_composed_image(std::optional<oci::digest> digest, label_config label,
                    std::string description, std::vector<named_layer> layers,
                    std::map<uenv::name, image_view> views,
                    std::optional<uenv::name> default_view) {
    return composed_image::checked(std::move(digest), std::move(label),
                                   std::move(description), std::move(layers),
                                   std::move(views), std::move(default_view));
}

util::expected<composed_image, std::string> relabel(const composed_image& img,
                                                    const label_fields& f) {
    return make_composed_image(std::nullopt, with_fields(img.label(), f),
                               img.description(), img.layers(), img.views(),
                               img.default_view());
}

util::expected<composed_image, std::string> raise_layer(const layer& l) {
    return composed_image::checked(
        std::nullopt, l.label, l.description,
        {named_layer{.alias = l.label.name, .mount = l.mount, .layer = l}},
        image_views_of(l), l.default_view);
}

util::expected<composed_image, std::string>
promote(const layer& l, const std::map<uenv::name, std::string>& meta) {
    auto label = l.label;
    for (const auto& [key, value] : meta) {
        label.meta.insert_or_assign(key, value);
    }
    return composed_image::checked(
        std::nullopt, std::move(label), l.description,
        {named_layer{.alias = l.label.name, .mount = l.mount, .layer = l}},
        image_views_of(l), l.default_view);
}

image_or_layer::image_or_layer(composed_image image)
    : value_(std::move(image)) {
}

image_or_layer::image_or_layer(layer l) : value_(std::move(l)) {
}

bool image_or_layer::is_layer() const {
    return std::holds_alternative<layer>(value_);
}

const composed_image& image_or_layer::as_image() const {
    return std::get<composed_image>(value_);
}

const layer& image_or_layer::as_layer() const {
    return std::get<layer>(value_);
}

const label_config& image_or_layer::label() const {
    if (const auto* l = std::get_if<layer>(&value_)) {
        return l->label;
    }
    return std::get<composed_image>(value_).label();
}

std::vector<named_layer> image_or_layer::layers() const {
    if (const auto* l = std::get_if<layer>(&value_)) {
        return {named_layer{
            .alias = l->label.name, .mount = l->mount, .layer = *l}};
    }
    return std::get<composed_image>(value_).layers();
}

std::map<uenv::name, image_view> image_or_layer::views() const {
    if (const auto* l = std::get_if<layer>(&value_)) {
        return image_views_of(*l);
    }
    return std::get<composed_image>(value_).views();
}

std::optional<uenv::name> image_or_layer::default_view() const {
    if (const auto* l = std::get_if<layer>(&value_)) {
        return l->default_view;
    }
    return std::get<composed_image>(value_).default_view();
}

} // namespace uenv
