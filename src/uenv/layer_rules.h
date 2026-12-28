// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <map>
#include <string>
#include <vector>

#include <uenv/layer.h>
#include <uenv/name.h>
#include <uenv/view.h>

namespace uenv {

// A break of a rule of the layers and views of an image or a session.
//
// In an image, each break is an error. In a session, a rule set can relax a
// break of kind overlay (--ignore-overlay) or move (--force): it is then a
// warning.
struct rule_break {
    enum class kind_t {
        // always an error
        hard,
        // a rule of an overlay stack: --ignore-overlay relaxes it
        overlay,
        // a layer that is not relocatable, away from its build mount point:
        // --force relaxes it
        move,
    };
    kind_t kind;
    // the message, if the break is an error
    std::string error;
    // what a user who starts a session can do about it: empty if there is
    // nothing to add
    std::string hint = {};
    // the message, if a rule set relaxes the break
    std::string warning = {};
};

// A list of layers, sorted, with each break of the rules of the list. Only
// make() makes one, so the layers are always sorted, and the breaks are those
// of the layers. Which breaks are errors is for the caller to decide.
class checked_layers {
  public:
    // Sort the layers by their mount point. The sort is stable: the layers of
    // an overlay stack have the same mount point, and keep their order, from
    // the bottom to the top. A parent mount point comes before the mount
    // points in it, so the result is also an order in which to mount the
    // layers. Then find the breaks of the rules:
    //  - two layers with the same alias
    //  - a layer that is not relocatable, at a mount point that is not its
    //    build mount point (move)
    //  - the same layer two times in one overlay stack
    //  - an overlay layer at the bottom of a stack, or alone at a mount point
    //    (overlay)
    //  - a layer above the bottom of a stack that is not an overlay layer
    //    (overlay)
    static checked_layers make(std::vector<named_layer> layers);

    const std::vector<named_layer>& layers() const;
    // in the order of the layers
    const std::vector<rule_break>& breaks() const;
    // the sorted layers, to move into an image or a session
    std::vector<named_layer> take() &&;

  private:
    checked_layers(std::vector<named_layer> layers,
                   std::vector<rule_break> breaks);

    std::vector<named_layer> layers_;
    std::vector<rule_break> breaks_;
};

// The breaks of the rules of the views of an image, with the layers in
// `layers`:
//  - an image view that includes an alias or a layer view that does not
//    exist
//  - a default view that is not a view
// Each break is hard. The views of a stored image have names, and the views
// of a session have the name of their uenv too.
std::vector<rule_break>
check_views(const std::vector<named_layer>& layers,
            const std::map<uenv::name, image_view>& views,
            const std::vector<uenv::name>& default_views);
std::vector<rule_break>
check_views(const std::vector<named_layer>& layers,
            const std::map<image_view_name, image_view>& views,
            const std::vector<image_view_name>& default_views);

} // namespace uenv
