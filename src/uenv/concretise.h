// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <uenv/mount_point.h>
#include <uenv/session.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>

namespace uenv {

// A view that a concrete_image loads.
struct loaded_view {
    // the name of the view in the session, as in UENV_VIEW
    view_request name;
    // the uenv of the session that has the view: for a layer view, the first
    // uenv that has the layer
    uenv::name uenv;
    // the layer views that it loads: the includes of an image view, or the
    // layer view itself
    std::vector<layer_view_ref> layer_views;
};

// What uenv run, uenv start and the Slurm plugin apply: the file system images
// to mount, and the patches to the environment. It is never stored.
struct concrete_image {
    // (file system image, mount point), in the order of the layers of the
    // session: sorted by mount point
    std::vector<std::pair<std::filesystem::path, mount_point>> mounts;
    // applied in order, one at a time
    std::vector<envvars::patch> patches;
    // the views that the patches load, in order: their names are the value of
    // UENV_VIEW
    std::vector<loaded_view> views;
};

// Make the concrete_image of a session, in four steps:
//
// 1. The mount list: the file of each layer, at its mount point, in the order
//    of the layers. A layer with no local file (not pulled) is an error.
// 2. Replace @uenv-root@ in each layer view with the mount point of the layer
//    in the session.
// 3. Find each view in views: an image view first, else a layer view
//    (alias:view). A name with no prefix is the view of the one uenv that has
//    a view with that name. Then, if use_default_views, add the default view
//    of each uenv that has no view in views, in the order of the list.
// 4. The patches: for an image view, the patch of each layer view that it
//    includes, then its own env. For a layer view, its patch.
//
// This is the last step before a session starts: the session keeps the
// structure that compose needs (@uenv-root@, the includes), and the result
// does not. The calling environment is not read, and no ${@NAME@} is
// expanded: the caller applies the patches to its own environment.
util::expected<concrete_image, std::string>
concretise(const session& s, const std::vector<view_request>& views,
           bool use_default_views);

} // namespace uenv
