#!/bin/sh
# Tests the hardware-free code on this computer. Run "pio pkg install" (or a build) once first.
cd "$(dirname "$0")/.." || exit 1
c++ -std=c++17 -Wall -Wextra -fsanitize=address,undefined -I .pio/libdeps/cardputer/ArduinoJson/src \
  test/test_core.cpp -o test/run_tests && ./test/run_tests
