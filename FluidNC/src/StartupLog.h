// Copyright (c) 2021 -  Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "Config.h"

#include "Channel.h"
#include <string>

class StartupLog : public Channel {
public:
    StartupLog();
    virtual ~StartupLog();

    size_t write(uint8_t data) override;

    static void        dump(Channel& channel);
    static std::string text();  // the messages as they are now (DpcUp/DpcCommission.cpp)
};

extern StartupLog startupLog;
