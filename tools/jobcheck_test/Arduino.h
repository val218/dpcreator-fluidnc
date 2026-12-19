// Minimal Arduino.h for the JobCheck host test (run.sh).
#pragma once
#include <cstdint>
#include <chrono>
inline uint32_t micros(){ return (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline uint32_t millis(){ return micros()/1000; }
#include "Print.h"
#include "Stream.h"
#include "String.h"
#include "IPAddress.h"
using namespace arduino;
