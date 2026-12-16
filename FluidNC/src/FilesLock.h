// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// While a job runs - or the machine moves - the SD card, the flash and the
// internal RAM belong to it. Uploads and file changes from the network
// (WebUI uploads, WebDAV PUT/MKCOL/MOVE/DELETE/COPY, WebUI and update
// staging) are refused until it ends: they would compete with the job for
// the SPI bus and for internal RAM, and a flash write stalls the tasks that
// feed the planner. Reading (listing, downloading) is still allowed.
#pragma once

#include "Job.h"
#include "State.h"

inline bool files_locked() {
    return Job::active() ||
           !(state_is(State::Idle) || state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Sleep));
}

constexpr const char* FILES_LOCKED_MSG = "A job is running: upload or change files after it ends";
