#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Median wall time (ms) of single br commands on one workspace; one writer.
# usage: time.sh BR DIR N [extra br flags]
BR=$1; D=$2; N=$3; shift 3; cd "$D" || exit 2
ms() { local s e; s=$(perl -MTime::HiRes=time -e 'printf "%.0f", time*1000'); "$@" >/dev/null 2>&1; e=$(perl -MTime::HiRes=time -e 'printf "%.0f", time*1000'); echo $((e-s)); }
med() { sort -n | awk '{a[NR]=$1} END {print a[int((NR+1)/2)]}'; }
ID=$("$BR" "$@" q "probe" 2>/dev/null | tail -1)
for op in q update label comment list; do
  for i in $(seq $N); do case $op in
    q) ms "$BR" "$@" q "t $i" ;;
    update) ms "$BR" "$@" update "$ID" --priority $((i%5)) ;;
    label) ms "$BR" "$@" label add "$ID" "l$i" ;;
    comment) ms "$BR" "$@" comments add "$ID" "c $i" ;;
    list) ms "$BR" "$@" list --json ;;
  esac; done | med | xargs printf '%s=%sms ' $op
done; echo
