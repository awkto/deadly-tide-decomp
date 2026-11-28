#!/bin/bash
# Run on a Linux box (no GPU needed: Mesa llvmpipe Vulkan) with /root/vd_<STEM>/ from video_dump, rife-ncnn-vulkan
# 20221029 unpacked as /root/rife and build_pack.py beside this script. Writes /root/packs/<STEM>.S60.
# Setup: apt-get install -y unzip mesa-vulkan-drivers python3-pil
cd /root
one(){ sd=$1; d=$(dirname $sd); stem=${d#vd_}; s=$(basename $sd); o=rife_$stem/$s; n=$(ls $sd | wc -l)
  [ -f $o/.done ] && return; rm -rf $o; mkdir -p $o
  rife/rife-ncnn-vulkan -i $sd -o $o -m rife/rife-v4.6 -n $((n*4)) -j 1:3:2 >/dev/null 2>&1 && touch $o/.done && echo "$stem $s ($n frames) $(date +%T)"; }
export -f one
# biggest segments first so the two lanes finish together
for sd in vd_*/s*; do echo "$(ls $sd | wc -l) $sd"; done | sort -rn | awk '{print $2}' | xargs -P2 -I{} bash -c 'one {}'
mkdir -p packs
for d in vd_*; do python3 -I build_pack.py $d rife_${d#vd_} packs/${d#vd_}.S60; done
echo JOB_DONE
