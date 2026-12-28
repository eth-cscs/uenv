// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <uenv/image.h>
#include <uenv/layer.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/view.h>
#include <util/expected.h>

namespace uenv {

// One item of the list that a user gives to uenv run, uenv start or
// srun --uenv, [alias=]label[:mount], after the label is looked up: the
// image or the layer that it names.
struct resolved_uenv {
    std::optional<uenv::name> alias;
    std::optional<mount_point> mount;
    // an image, a layer (+label), or a squashfs file (a layer with no layer
    // manifest). Only a layer can move.
    image_or_layer source;
};

// The checks of a session that a user can relax. Only uenv run and uenv start
// have the options.
struct rule_set {
    // --ignore-overlay: a break of the rules of an overlay stack is a warning
    bool ignore_overlay = false;
    // --force: a move of a layer that is not relocatable is a warning
    bool force = false;
};

// What the session has of one item of the list: the name of the item, and
// the aliases in the session of its layers. A layer that two items share is
// in both. The rest of what UENV_SESSION shows (the label, the kind, the
// repository and the views that are loaded) comes from the item, and from
// concretise.
struct session_item {
    // the alias of the item, or the name of its config
    uenv::name name;
    // in the order of the layers of the item
    std::vector<uenv::name> layers;
};

class session;

// Make the session of a list of items, in two steps.
//
// The runtime merge puts the items in one list of layers and views:
//
// - The name of an item is its alias, else the name of its config. Two items
//   with the same name are an error.
// - One item with no alias and no mount point keeps its names: its views
//   have no item. Any other list names each view item:view, and the alias in
//   each include is the alias of the layer in the session.
// - The one layer of an item with one layer takes the name of the item as
//   its alias, and the mount point of the item, if it has one.
// - Only a layer can move: an image stays at the mount points of its config.
// - A layer of an earlier item (the same digest at the same mount point) is
//   mounted one time, and keeps its first place in a stack.
// - A clash with the alias of a layer of an earlier item renames the later
//   layer <item>.<alias>, with a warning.
// - Layers of different items at one mount point make one overlay stack, in
//   the order of the list.
// - The default views are the default view of each item, in order.
//
// Then the check sorts the layers, and applies the checks of layer_rules.h.
// The rule set can relax a break of the rules of an overlay stack, or a move
// of a layer that is not relocatable, which is then a warning. The check stops
// at the first error. make_session is the only function that makes a session.
util::expected<session, std::string>
make_session(std::vector<resolved_uenv> items, const rule_set& rules);

// What uenv starts: the layers to mount, and the views that can be loaded. A
// session is not an image: uenv never stores it.
class session {
  public:
    // sorted, as in an image
    const std::vector<named_layer>& layers() const;
    const std::map<image_view_name, image_view>& views() const;
    // the default view of each item, in the order of the list
    const std::vector<image_view_name>& default_views() const;
    // for the user to read: each alias that the merge renamed, and each check
    // that the rule set relaxed
    const std::vector<std::string>& warnings() const;
    // the items of the list, in order
    const std::vector<session_item>& session_items() const;

  private:
    session(std::vector<named_layer> layers,
            std::map<image_view_name, image_view> views,
            std::vector<image_view_name> default_views,
            std::vector<std::string> warnings,
            std::vector<session_item> session_items);
    friend util::expected<session, std::string>
    make_session(std::vector<resolved_uenv>, const rule_set&);

    std::vector<named_layer> layers_;
    std::map<image_view_name, image_view> views_;
    std::vector<image_view_name> default_views_;
    std::vector<std::string> warnings_;
    std::vector<session_item> session_items_;
};

} // namespace uenv
