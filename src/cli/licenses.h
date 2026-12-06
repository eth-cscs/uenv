// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <argparse/argparse.h>

#include "uenv.h"

namespace uenv {

// the `uenv licenses` command
argparse::command licenses_command(const global_settings& settings);

} // namespace uenv
