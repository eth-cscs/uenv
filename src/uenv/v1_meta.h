// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <string>

#include <uenv/layer.h>
#include <uenv/meta.h>
#include <util/expected.h>

namespace uenv::v1 {

// The layer config of the meta/env.json of a uenv v1 image. Each field of
// meta/env.json is parsed here, where the v1 data enters the model. A v1 image
// has no version and no release in its meta data, it is not relocatable, and
// it is not an overlay layer.
util::expected<layer_config, std::string> make_layer_config(const meta& m);

} // namespace uenv::v1
