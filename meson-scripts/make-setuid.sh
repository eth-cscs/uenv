#!/usr/bin/env bash
# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

source="$1"
target="$2"

sudo cp $source $target
sudo chown root:root "${target}"
sudo chmod u+s "${target}"

