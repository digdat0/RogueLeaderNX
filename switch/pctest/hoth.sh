#!/bin/sh
# RL-NX (Stage173): one scripted Hoth run on the PC. args: <name> <seconds> [KEY=VALUE...]
cd "$(dirname "$0")/../.." || exit 1
n=$1; s=$2; shift 2
exec py -3 switch/pctest/run_pc.py "$n" "$s" R2_MENU_SPEED=4 R2_UNLOCKS=5:0 "R2_ROUTE=$(cat build-switch/pc/${ROUTE:-route_hoth}.txt)" "$@"
