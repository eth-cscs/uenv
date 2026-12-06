#!/usr/bin/env bash
# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause
#
# Check that every source file of uenv starts with an SPDX-FileCopyrightText
# line and an SPDX-License-Identifier line, within its first five lines (after
# any #! line, and with a second copyright line where code from another
# project was adapted). Run from the root of the repository.
#
# Covered: the files that we wrote and that can hold a comment. Not covered:
# documentation, data (JSON, test images, module files), the tool
# configuration dotfiles, extern/ and the upstream subprojects (only the wraps
# and our own packagefiles are tracked in subprojects/).

set -euo pipefail

files=$(git ls-files -- \
    '*.cpp' '*.h' '*.h.in' '*.hpp.in' \
    '*meson.build' 'meson_options.txt' \
    '*.sh' '*.py' '*.bats' '*.bash' '*.bash.in' \
    '.github/*.yml' \
    'packaging/uenv.spec' 'packaging/macros/*' 'packaging/dockerfiles/*' \
    'src/cli/completion/_uenv' \
    'test/integration/elastic_mock' 'test/integration/listing_mock' \
    'test/integration/registry_ctl' 'test/integration/install-bats' \
    'test/integration/install-zot' \
    'test/setup/setup' 'test/setup/apptool/*/bin/*' \
    ':!extern/')

missing=0
for f in $files; do
    header=$(head -n 5 "$f")
    for tag in SPDX-FileCopyrightText SPDX-License-Identifier; do
        if ! grep -q "$tag: " <<<"$header"; then
            echo "$f: no $tag line in the first five lines"
            missing=1
        fi
    done
done
if ((missing)); then
    echo "start the file with these lines (with '#' instead of '//' in scripts):"
    echo "    // SPDX-FileCopyrightText: ETH Zürich"
    echo "    // SPDX-License-Identifier: BSD-3-Clause"
    echo "see \"Code Style\" in CLAUDE.md"
    exit 1
fi
echo "$(echo "$files" | wc -l) files checked"
