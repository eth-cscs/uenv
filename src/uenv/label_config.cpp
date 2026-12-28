// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>

#include <fmt/core.h>

#include <uenv/label_config.h>

namespace uenv {

std::string format_as(const label_config& c) {
    if (!c.version || !c.release) {
        return c.name.string();
    }
    return fmt::format("{}/{}:{}", c.name, *c.version, *c.release);
}

} // namespace uenv
