// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <fmt/core.h>

#include <uenv/layer.h>
#include <uenv/layer_rules.h>
#include <uenv/name.h>
#include <uenv/view.h>

namespace uenv {

namespace {

using kind_t = rule_break::kind_t;

// The same layer: the same layer manifest, or for a squashfs file that a
// user starts directly, the same file.
bool same_layer(const layer& a, const layer& b) {
    if (a.digest() || b.digest()) {
        return a.digest() == b.digest();
    }
    if (a.store.file || b.store.file) {
        return a.store.file == b.store.file;
    }
    return false;
}

const named_layer* find_alias(const std::vector<named_layer>& layers,
                              const uenv::name& alias) {
    for (const auto& l : layers) {
        if (l.alias == alias) {
            return &l;
        }
    }
    return nullptr;
}

// the breaks of the overlay stack layers[first, end): all its layers have
// the same mount point
void check_stack(const std::vector<named_layer>& layers, std::size_t first,
                 std::size_t end, std::vector<rule_break>& out) {
    const auto& bottom = layers[first];
    const auto& mount = bottom.mount;

    for (std::size_t i = first + 1; i < end; ++i) {
        for (std::size_t j = first; j < i; ++j) {
            if (same_layer(layers[j].layer, layers[i].layer)) {
                out.push_back(
                    {.kind = kind_t::hard,
                     .error = fmt::format(
                         "the layers '{}' and '{}' are the same layer: one "
                         "layer can be in the overlay stack at {} only one "
                         "time",
                         layers[j].alias, layers[i].alias, mount)});
            }
        }
    }

    if (bottom.layer.overlay) {
        const bool alone = end == first + 1;
        out.push_back(
            {.kind = kind_t::overlay,
             .error = alone ? fmt::format("the layer '{}' is an overlay layer: "
                                          "it needs a base below it at {}",
                                          bottom.alias, mount)
                            : fmt::format("the layer '{}' is an overlay layer: "
                                          "it must go on top of a different "
                                          "layer at {}, not at the bottom",
                                          bottom.alias, mount),
             .hint = alone ? "give the base first in the list, or use "
                             "--ignore-overlay to inspect the layer alone"
                           : "use --ignore-overlay to mount it at the bottom",
             .warning =
                 fmt::format("the layer '{}' is an overlay layer: "
                             "--ignore-overlay mounts it {} {}",
                             bottom.alias,
                             alone ? "alone at" : "at the bottom of", mount)});
    }

    for (std::size_t i = first + 1; i < end; ++i) {
        const auto& l = layers[i];
        if (!l.layer.overlay) {
            out.push_back(
                {.kind = kind_t::overlay,
                 .error = fmt::format(
                     "the layers '{}' and '{}' have the same mount point {}, "
                     "but '{}' is not an overlay layer: only an overlay layer "
                     "can go on top of a different layer",
                     layers[i - 1].alias, l.alias, mount, l.alias),
                 .hint = "use --ignore-overlay to mount it on top",
                 .warning = fmt::format(
                     "the layer '{}' is not an overlay layer: "
                     "--ignore-overlay mounts it on top of '{}' at {}",
                     l.alias, layers[i - 1].alias, mount)});
        }
    }
}

// The breaks of the views of an image or a session: each include must name a
// layer in layers and a view of that layer, and each default view must be one
// of views. A template, because an image keys its views by name, and a
// session by image_view_name.
template <typename Key>
std::vector<rule_break> views_breaks(const std::vector<named_layer>& layers,
                                     const std::map<Key, image_view>& views,
                                     const std::vector<Key>& default_views) {
    std::vector<rule_break> out;
    for (const auto& [name, v] : views) {
        for (const auto& inc : v.include) {
            const auto* l = find_alias(layers, inc.alias);
            if (!l) {
                out.push_back(
                    {.kind = kind_t::hard,
                     .error = fmt::format(
                         "the image view '{}' includes '{}', but there is no "
                         "layer with the alias '{}'",
                         name, inc, inc.alias)});
            } else if (!l->layer.views.contains(inc.view)) {
                out.push_back(
                    {.kind = kind_t::hard,
                     .error = fmt::format("the image view '{}' includes '{}', "
                                          "but the layer '{}' has no view '{}'",
                                          name, inc, inc.alias, inc.view)});
            }
        }
    }
    for (const auto& d : default_views) {
        if (!views.contains(d)) {
            out.push_back(
                {.kind = kind_t::hard,
                 .error = fmt::format(
                     "the default view '{}' is not a view of the image", d)});
        }
    }
    return out;
}

void sort_layers(std::vector<named_layer>& layers) {
    std::stable_sort(layers.begin(), layers.end(),
                     [](const named_layer& a, const named_layer& b) {
                         return a.mount < b.mount;
                     });
}

// the breaks of the rules of the layers, which are sorted
std::vector<rule_break> check_layers(const std::vector<named_layer>& layers) {
    std::vector<rule_break> out;

    std::set<uenv::name> aliases;
    for (const auto& l : layers) {
        if (!aliases.insert(l.alias).second) {
            out.push_back(
                {.kind = kind_t::hard,
                 .error = fmt::format("two layers have the same alias '{}'",
                                      l.alias)});
        }
        if (!l.layer.relocatable && l.mount != l.layer.mount) {
            out.push_back(
                {.kind = kind_t::move,
                 .error = fmt::format("the layer '{}' is not relocatable: it "
                                      "can only be mounted at {}, not {}",
                                      l.alias, l.layer.mount, l.mount),
                 .hint = "use --force to mount it there",
                 .warning = fmt::format(
                     "the layer '{}' is not relocatable: --force mounts it "
                     "at {}, and its views can have wrong paths",
                     l.alias, l.mount)});
        }
    }

    // each overlay stack: the layers at one mount point, next to each other
    for (std::size_t first = 0; first < layers.size();) {
        std::size_t end = first + 1;
        while (end < layers.size() &&
               layers[end].mount == layers[first].mount) {
            ++end;
        }
        check_stack(layers, first, end, out);
        first = end;
    }
    return out;
}

} // namespace

checked_layers::checked_layers(std::vector<named_layer> layers,
                               std::vector<rule_break> breaks)
    : layers_(std::move(layers)), breaks_(std::move(breaks)) {
}

checked_layers checked_layers::make(std::vector<named_layer> layers) {
    sort_layers(layers);
    auto breaks = check_layers(layers);
    return checked_layers(std::move(layers), std::move(breaks));
}

const std::vector<named_layer>& checked_layers::layers() const {
    return layers_;
}

const std::vector<rule_break>& checked_layers::breaks() const {
    return breaks_;
}

std::vector<named_layer> checked_layers::take() && {
    return std::move(layers_);
}

std::vector<rule_break>
check_views(const std::vector<named_layer>& layers,
            const std::map<uenv::name, image_view>& views,
            const std::vector<uenv::name>& default_views) {
    return views_breaks(layers, views, default_views);
}

std::vector<rule_break>
check_views(const std::vector<named_layer>& layers,
            const std::map<image_view_name, image_view>& views,
            const std::vector<image_view_name>& default_views) {
    return views_breaks(layers, views, default_views);
}

} // namespace uenv
