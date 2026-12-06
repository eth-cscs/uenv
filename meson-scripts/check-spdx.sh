#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
#
# Check that every source file of uenv has an SPDX-License-Identifier line in
# its first three lines. Run from the root of the repository.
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
    if ! head -n 3 "$f" | grep -q 'SPDX-License-Identifier: '; then
        echo "$f: no SPDX-License-Identifier line in the first three lines"
        missing=1
    fi
done
if ((missing)); then
    echo "add '// SPDX-License-Identifier: BSD-3-Clause' (or with '#'): see"
    echo "\"Licences and borrowed code\" in CLAUDE.md"
    exit 1
fi
echo "$(echo "$files" | wc -l) files checked"
