// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <oci/digest.h>
#include <uenv/label_config.h>
#include <uenv/layer.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/expected.h>

namespace uenv {

class composed_image;

// An image from its parts, as it is read: the layers in any order, which are
// sorted. digest is the digest of the stored index, or none for an image that
// is not stored yet.
util::expected<composed_image, std::string>
make_composed_image(std::optional<oci::digest> digest, label_config label,
                    std::string description, std::vector<named_layer> layers,
                    std::map<uenv::name, image_view> views,
                    std::optional<uenv::name> default_view);

// The raise of a layer: an image with the label and the description of the
// layer, the layer at its build mount point, with the name of the layer as its
// alias, and an image view for each layer view.
// It has no digest: the raise stores nothing.
util::expected<composed_image, std::string> raise_layer(const layer& l);

// A promotion: the raise of a layer, with the keys of meta added to the meta of
// the layer (a key that the layer has gets the new value). It has no digest:
// its identity is the digest of the index that uenv writes when it stores it.
util::expected<composed_image, std::string>
promote(const layer& l, const std::map<uenv::name, std::string>& meta);

// The image img, with the fields f in its label: a copy that changes an image.
// The layers, the description and the views do not change. It has no digest:
// it is a new image, whose identity is the digest of the index that uenv
// writes.
util::expected<composed_image, std::string> relabel(const composed_image& img,
                                                    const label_fields& f);

// An image that uenv can store, push and compose. Only the functions above
// make one. Each sorts the layers and applies the checks of layer_rules.h
// (checked_layers and check_views). Each break is an error: no option relaxes a
// check of an image, as a rule_set does for a session. Thus each
// composed_image is valid. Its fields can only be read.
class composed_image {
  public:
    // the digest of the index: none for an image that is not stored yet
    const std::optional<oci::digest>& digest() const;
    // sorted by mount point: the layers of an overlay stack are next to each
    // other, from the bottom to the top
    const std::vector<named_layer>& layers() const;
    const label_config& label() const;
    const std::string& description() const;
    const std::map<uenv::name, image_view>& views() const;
    const std::optional<uenv::name>& default_view() const;

  private:
    // sort the layers, then apply the checks
    static util::expected<composed_image, std::string>
    checked(std::optional<oci::digest> digest, label_config label,
            std::string description, std::vector<named_layer> layers,
            std::map<uenv::name, image_view> views,
            std::optional<uenv::name> default_view);

    composed_image(std::optional<oci::digest> digest,
                   std::vector<named_layer> layers, label_config label,
                   std::string description,
                   std::map<uenv::name, image_view> views,
                   std::optional<uenv::name> default_view);

    friend util::expected<composed_image, std::string>
        make_composed_image(std::optional<oci::digest>, label_config,
                            std::string, std::vector<named_layer>,
                            std::map<uenv::name, image_view>,
                            std::optional<uenv::name>);
    friend util::expected<composed_image, std::string>
    raise_layer(const layer&);
    friend util::expected<composed_image, std::string>
    promote(const layer&, const std::map<uenv::name, std::string>&);

    std::optional<oci::digest> digest_;
    std::vector<named_layer> layers_;
    label_config label_;
    std::string description_;
    std::map<uenv::name, image_view> views_;
    std::optional<uenv::name> default_view_;
};

//
// what a label or a digest names
//

// An image (an index), or a layer on its own (a layer manifest). A squashfs
// file that a user gives is a layer with no layer manifest. The functions
// give what both kinds have, for the runtime merge.
class image_or_layer {
  public:
    image_or_layer(composed_image image);
    image_or_layer(layer l);

    bool is_layer() const;
    // the image, if !is_layer(), or the layer, if is_layer(). It is an error to
    // ask for the other kind: std::bad_variant_access is thrown.
    const composed_image& as_image() const;
    const layer& as_layer() const;
    const label_config& label() const;
    // the layers of an image, or the one layer of a layer: at its build mount
    // point, with its name as its alias
    std::vector<named_layer> layers() const;
    // the views of an image, or an image view for each view of a layer, as in
    // a raise
    std::map<uenv::name, image_view> views() const;
    std::optional<uenv::name> default_view() const;

  private:
    std::variant<composed_image, layer> value_;
};

} // namespace uenv
