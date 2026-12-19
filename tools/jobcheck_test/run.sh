#!/bin/sh
# Host test of JobCheck (the R3.1 pre-run checks): the real scanner against
# known G-code, with a stub machine (work area X 0..1220, Y 0..2440, Z -100..0;
# G54 at X100 Y100 Z-50). Needs the Arduino-Emulator API headers:
#   git clone https://github.com/pschatzmann/Arduino-Emulator ; export ARDUINO_EMU=<its path>
# Run from the repository root:  sh tools/jobcheck_test/run.sh
set -e
H=${ARDUINO_EMU:?set ARDUINO_EMU to the Arduino-Emulator checkout}
D=tools/jobcheck_test
g++ -std=gnu++20 -O0 -g -I$D -IFluidNC/src -IFluidNC/include -IFluidNC/capture -I$H/ArduinoCore-API/api \
    -IX86TestSupport/TestSupport $D/test.cpp FluidNC/src/JobCheck.cpp $H/ArduinoCore-API/api/Print.cpp \
    $H/ArduinoCore-API/api/IPAddress.cpp -include $D/Arduino.h -x c++ $D/string_stub.cpp -o /tmp/jobcheck_test
/tmp/jobcheck_test
