// PathRetrace.h - $Retrace/RunFrom (start a job from a G-code line, with the
// modal state scanned up to it). The old path retrace was replaced by $Rewind
// (Rewind.h); its commands answer "replaced".
#pragma once

bool retrace_handle_command(const char* line);
void retrace_init();
