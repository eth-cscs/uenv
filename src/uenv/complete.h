// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// Candidates for the tab completion of the values of uenv arguments: labels,
// labels in a remote registry, uenv descriptions, views, systems, repositories
// and paths.
//
// These are pure functions of the text typed so far and of data that the
// caller has already loaded (repository records, cached registry listings,
// image meta data), apart from
// the paths, which are listed from the file system. The value of each
// candidate replaces the whole of `prefix`.

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <argparse/complete.h>
#include <uenv/label_config.h>
#include <uenv/record_print.h>
#include <uenv/repo_config.h>
#include <uenv/session.h>
#include <util/envvars.h>

namespace uenv {

using argparse::candidate;

// Which paths to offer. Directories are always offered, so that the user can
// descend into them; their values end in '/'.
struct path_filter {
    // offer files, not only directories
    bool files = true;
    // if set, only offer files whose name matches this glob
    std::optional<std::string> glob;
};

// Paths that start with `prefix`, relative to the current working directory
// unless absolute. A leading `~/` and variables ($HOME/) in the directory are
// expanded using `env` to list it, and kept in the values. Hidden files are
// offered only if the last component of `prefix` starts with '.'.
std::vector<candidate> complete_path(std::string_view prefix,
                                     const path_filter& filter,
                                     const envvars::state& env);

// The labels of the records, as name/version:release. Without the layer
// marker '+', the labels of the images are offered, and with it the labels of
// the layers. Only the records on `system` (if set) are offered, unless the
// user has typed '@' to give the system, in which case the labels of every
// system are offered with it. Once '%' has been typed the uarch is added. The
// system and the uarch are the values of the label keys: a record that does
// not have a key is offered on each system, with no value for the key.
std::vector<candidate> complete_label(std::string_view prefix,
                                      const std::vector<object_record>& records,
                                      const std::optional<std::string>& system,
                                      const label_keys& keys);

// One uenv of the list of uenv run and uenv start: [alias=][+]label or a path
// to a squashfs file, either of which can be followed by :mount-point. The
// alias is not completed. Squashfs files are offered if the prefix looks like
// a path (a relative path must start with ./ to be read as one), and in the
// current directory if nothing has been typed and there are no labels to
// offer.
std::vector<candidate> complete_uenv(std::string_view prefix,
                                     const std::vector<object_record>& records,
                                     const std::optional<std::string>& system,
                                     const label_keys& keys,
                                     const envvars::state& env);

// A comma separated list of uenvs (uenv start, uenv run).
std::vector<candidate>
complete_uenv_list(std::string_view prefix,
                   const std::vector<object_record>& records,
                   const std::optional<std::string>& system,
                   const label_keys& keys, const envvars::state& env);

// A comma separated list of views (--view), of the session of the uenvs on
// the command line: each image view, with the name that the session gives it
// (view, or uenv:view), and each layer view, as alias:view.
std::vector<candidate> complete_views(std::string_view prefix,
                                      const session& s);

// The records of a registry, by the text before the "::" of an address: empty
// if none are known.
using registry_records =
    std::function<std::vector<object_record>(const std::string&)>;

// The registries, as registry::
std::vector<candidate>
complete_registry(std::string_view prefix,
                  const std::vector<std::string>& registries);

// A label in a registry, registry::[+]label, with the records of each registry
// given by `records` (see complete_label). If `default_registry` is set, the
// labels in it are offered without a registry, and the registries are offered
// once something has been typed (uenv image pull). Otherwise the registries
// are offered first (uenv image delete).
std::vector<candidate> complete_registry_label(
    std::string_view prefix, const std::vector<std::string>& registries,
    const std::optional<std::string>& default_registry,
    const registry_records& records, const std::optional<std::string>& system,
    const label_keys& keys);

// The destination of an image that is copied or pushed to a registry: a
// registry, then registry::name/version: of the source, leaving the release to
// the user. Once '@' follows the release, the source's @system%uarch is
// offered. The label of a layer can not change, so for a layer only the
// registry is offered.
std::vector<candidate> complete_registry_destination(
    std::string_view prefix, const std::vector<std::string>& registries,
    const std::vector<object_record>& sources, const label_keys& keys);

// The systems that the records are for: the values of the label key at.
std::vector<candidate>
complete_system(std::string_view prefix,
                const std::vector<object_record>& records,
                const label_keys& keys);

// A comma separated list of repositories (--repo): each is the name of a
// configured repository, a path, or name=path.
std::vector<candidate> complete_repo(std::string_view prefix,
                                     const repo_list& repos,
                                     const envvars::state& env);

// A word as the shell would pass it to a command: quotes and backslash
// escapes are removed. The word can be incomplete (e.g. an open quote), and
// no expansion is performed.
std::string shell_unquote(std::string_view word);

// A complete word as the shell would pass it to a command: unquoted, with a
// leading ~ (on its own, or followed by /) replaced by HOME, and variables
// ($NAME, ${NAME}) outside single quotes replaced by their values in `env`.
// Completion is given the words as they were typed, before expansion.
std::string shell_expand(std::string_view word, const envvars::state& env);

} // namespace uenv
