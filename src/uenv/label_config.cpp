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

bool label_fields::empty() const {
    return !name && !version && !release && meta.empty();
}

label_config with_fields(label_config c, const label_fields& f) {
    if (f.name) {
        c.name = *f.name;
    }
    if (f.version) {
        c.version = f.version;
    }
    if (f.release) {
        c.release = f.release;
    }
    for (const auto& [key, value] : f.meta) {
        c.meta.insert_or_assign(key, value);
    }
    return c;
}

} // namespace uenv
