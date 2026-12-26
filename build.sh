#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright (C) 2026 theofficialgman
#
# build.sh [include dir]: build the layer next to its manifest (needs Vulkan headers 1.3.274 or newer)
cd "$(dirname "$0")"; ${CC:-aarch64-linux-gnu-gcc} -O2 -Wall -fPIC -shared -fvisibility=hidden ${1:+-I$1} vkvideofix.c -o libVkLayer_vkvideofix.so -Wl,-Bsymbolic -Wl,-z,defs -ldl -lpthread
