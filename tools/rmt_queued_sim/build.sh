#!/bin/sh
# Builds and runs the RMT_Queued simulation. Usage: ./build.sh <path to FluidNC/>
set -e
R=${1:-$(dirname "$0")/../../FluidNC}
D=$(dirname "$0")
mkdir -p "$D/build"
# A copy, so that its #include "Platform.h" finds the mock, not esp32s3/Platform.h
cp "$R/esp32/esp32s3/rmt_engine_queued_s3.cpp" "$D/build/"
g++ -std=gnu++17 -O1 -g -Wall -Wno-unused-function -Wno-unused-variable \
    -I"$D/build" -I"$D/mock" -I"$R/include" "$D/sim.cpp" -o "$D/build/sim"
"$D/build/sim"
