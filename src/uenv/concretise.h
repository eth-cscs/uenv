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

// What uenv run, uenv start and the Slurm plugin apply: the file system images
// to mount, and the patches to the environment. It is never stored.
struct concrete_image {
    // (file system image, mount point), in the order of the layers of the
    // session: sorted by mount point
    std::vector<std::pair<std::filesystem::path, mount_point>> mounts;
    // applied in order, one at a time
    std::vector<envvars::patch> patches;
    // the views that the patches load, in order, with their names in the
    // session: the value of UENV_VIEW
    std::vector<view_request> views;
};

// The steps of 1-composition.md, "Concretisation": the mount list, then
// @uenv-root@ replaced in each layer view, then the views (an image view
// first, else a layer view), then the default view of each item that has no
// view in views, if use_default_views. The calling environment is not read,
// and no ${@NAME@} is expanded.
util::expected<concrete_image, std::string>
concretise(const session& s, const std::vector<view_request>& views,
           bool use_default_views);

} // namespace uenv
