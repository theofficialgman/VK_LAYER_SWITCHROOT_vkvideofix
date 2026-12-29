#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright (C) 2026 theofficialgman
#
# test.sh CLIP CODEC [THREADS] [RUNS]: decode through Vulkan and compare every frame with the software decoder.
# FF= an ffmpeg with Vulkan and without nvv4l2 (the fork uses nvv4l2 for these formats even with -hwaccel vulkan),
# The build next to this script is tested, not the installed one: the loader prefers an installed layer of the same name, so it gets another name.
# FMT=p010 for 10-bit clips. Run it on the Switch, with DISPLAY set.
D=$(cd "$(dirname "$0")" && pwd); F=$1 C=$2 T=${3:-4} N=${4:-1} FF=${FF:-ffmpeg} FMT=${FMT:-nv12} bad=0
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
sed -e 's/SWITCHROOT_vkvideofix"/SWITCHROOT_vkvideofix_test"/' -e "s|\./libVk|$D/libVk|" -e 's/"DISABLE_VKVIDEOFIX"/"DISABLE_VKVIDEOFIX_TEST"/' "$D/VkLayer_vkvideofix.json" >"$W/test.json"
"$FF" -v error -y -c:v "$C" -i "$F" -pix_fmt "$FMT" -f framemd5 "$W/sw" </dev/null || exit 1
for n in $(seq "$N"); do
  DISABLE_VKVIDEOFIX=1 VKVIDEOFIX_DEBUG=1 VK_LAYER_PATH=$W VK_INSTANCE_LAYERS=VK_LAYER_SWITCHROOT_vkvideofix_test timeout 300 "$FF" -v error -y -threads "$T" \
    -init_hw_device vulkan=v:0 -hwaccel vulkan -hwaccel_output_format vulkan -c:v "$C" -i "$F" -vf hwdownload,format="$FMT" \
    -f framemd5 "$W/vk" >"$W/log" 2>&1 </dev/null; e=$?
  r=$(paste <(grep -v '^#' "$W/sw" | awk '{print $NF}') <(grep -v '^#' "$W/vk" | awk '{print $NF}') |
    awk 'NF==2&&$1==$2{n++;next}{if(!f)f=NR}END{print n+0" of "NR" exact"(f?", first wrong "f:"")}')
  grep -vE "^vkvideofix: (picture|submit|driver|VP9: (up|session))|TEGRA" "$W/log" | sort | uniq -c | sort -rn | head -5 # anything unexpected
  s=$(grep -c "submit:" "$W/log"); echo "$(basename "$F") run $n: exit $e, $s hardware submits, $r"
  [ $e = 0 ] && [ "$s" -gt 0 ] && [[ $r != *wrong* ]] || bad=$((bad+1))
done; echo "$bad bad runs of $N"; [ $bad = 0 ]
