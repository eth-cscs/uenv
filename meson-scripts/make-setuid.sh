#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause

source="$1"
target="$2"

sudo cp $source $target
sudo chown root:root "${target}"
sudo chmod u+s "${target}"

