// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "EventPin.h"
#include "Types.h"

namespace Machine {
    class LimitPin : public EventPin {
    private:
        uint32_t _bitmask = 0;

        // _pHardLimits is a reference so the shared variable at the
        // Endstops level can be changed at runtime to control the
        // limit behavior dynamically.
        bool& _pHardLimits;

        // _pLimited is a reference to the _limited member of
        // the Motor class.  Setting it when the Limit ISR fires
        // lets the motor driver respond rapidly to a limit switch
        // touch, increasing the accuracy of homing
        // _pExtraLimited lets the limit control two motors, as with
        // CoreXY
        volatile bool* _pLimited      = nullptr;
        volatile bool* _pExtraLimited = nullptr;

        volatile MotorMask* _posLimits = nullptr;
        volatile MotorMask* _negLimits = nullptr;

    public:
        LimitPin(axis_t axis, motor_t motorNum, int8_t direction, bool& phardLimits);

        void trigger(bool active) override;

        void makeDualMask();  // makes this a mask for motor0 and motor1
        void setExtraMotorLimit(axis_t axis, motor_t motorNum);

        bool isHard() { return _pHardLimits; }

        // dpCREATOR: which way the axis went when its switch came: 1, -1, 0 not
        // known. limit_all_pin does not say which end it is.
        static int cameFrom(axis_t axis) { return _came[axis]; }
        static int8_t _came[MAX_N_AXIS];
        static float  _cameAt[MAX_N_AXIS];  // machine position of that touch

        // dpCREATOR: the probe shares this input (probe: use_z_limit_pin). While
        // a probe move runs (G38), both edges go to the probe and the input is
        // not a limit; otherwise it is the limit, as before.
        bool _alsoProbe = false;
        void init();

        axis_t  _axis;
        motor_t _motorNum;
    };
}
