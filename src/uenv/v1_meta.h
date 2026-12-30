// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>

#include <uenv/layer.h>
#include <uenv/meta.h>
#include <util/expected.h>

namespace uenv::v1 {

// The label of an image in the v1 database. The database is the truth in v1:
// its name replaces the name in meta/env.json, and its tag is the release.
struct v1_label {
    std::string name;
    std::string version;
    std::string tag;
};

// The layer config of the meta/env.json of a uenv v1 image. Each field of
// meta/env.json and of the label is parsed here, where the v1 data enters the
// model. A v1 image has no version and no release in its meta data: only the
// label gives them. It is relocatable, or an overlay layer, only if
// meta/env.json says so.
util::expected<layer_config, std::string>
make_layer_config(const meta& m, const std::optional<v1_label>& label = {});

} // namespace uenv::v1
