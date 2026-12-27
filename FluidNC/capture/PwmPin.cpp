// Copyright 2022 - Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  PWM capabilities provided by the ESP32 LEDC controller via the ESP-IDF driver
*/

#include "Driver/PwmPin.h"
#include "Config.h"

#include <cstdio>
#include <string>

PwmPin::PwmPin(pinnum_t gpio, bool invert, uint32_t frequency) : _gpio(gpio), _frequency(frequency) {
    _period = 1000000 / frequency;
}

// cppcheck-suppress unusedFunction
// Host build: the pulse length in microseconds goes to native_out/pwm<pin>
void PwmPin::setDuty(uint32_t duty) {
    static uint32_t last[64] = {};
    if (_gpio < 64 && last[_gpio] != duty + 1) {
        last[_gpio] = duty + 1;
        if (FILE* o = fopen(("native_out/pwm" + std::to_string(int(_gpio))).c_str(), "w")) {
            fprintf(o, "%.1f %u\n", 1e6 * duty / _period / _frequency, unsigned(_frequency));
            fclose(o);
        }
    }
}

PwmPin::~PwmPin() {}
