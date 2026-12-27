// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <string>
#include <string_view>

#include <uenv/mount_point.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/strings.h>

namespace uenv {

envvars::patch replace_root(const envvars::patch& p, const mount_point& mount) {
    const auto root = mount.string();
    envvars::patch out;
    for (const auto& [name, s] : p.scalars()) {
        out.update_scalar(name,
                          s.value ? std::optional{util::replace_all(
                                        *s.value, uenv_root_placeholder, root)}
                                  : std::nullopt);
    }
    for (const auto& [name, pp] : p.prefix_paths()) {
        for (auto u : pp.updates()) {
            for (auto& v : u.values) {
                v = util::replace_all(std::move(v), uenv_root_placeholder,
                                      root);
            }
            out.update_prefix_path(name, std::move(u));
        }
    }
    return out;
}

} // namespace uenv
