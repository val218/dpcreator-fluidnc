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

#include <string>

inline bool files_locked() {
    return Job::active() ||
           !(state_is(State::Idle) || state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Sleep));
}

constexpr const char* FILES_LOCKED_MSG = "A job is running: upload or change files after it ends";

// The file of an interrupted job (kept for recovery) - or a folder holding it -
// may not be deleted, moved or overwritten while the job can still be resumed.
// path: on the SD card ("/jobs/door.nc", with or without "/sd").
bool recov_protects(const std::string& path);
inline bool file_protected(const std::string& path) {
    return recov_protects(path);
}
constexpr const char* FILE_PROTECTED_MSG = "Kept for job recovery: resume or discard the interrupted job first";
