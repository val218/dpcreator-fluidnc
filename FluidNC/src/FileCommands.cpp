// Copyright (c) 2020 Mitch Bradley
// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "DpcPosition.h"  // job_allowed()
#include "Settings.h"
#include "WebUI/Authentication.h"
#include "Configuration/JsonGenerator.h"
#include "InputFile.h"    // InputFile
#include "VizGenerator.h"  // viz_job_started
#include "Recovery.h"      // recov_job_start
#include "MacroLib.h"      // macros: no preview / recovery
#include "Job.h"          // Job::
#include "Driver/sdspi.h"  // sd_card_hung()
#include "FilesLock.h"    // no file changes while a job runs
#include "xmodem.h"       // xmodemReceive(), xmodemTransmit()
#include "Serial.h"       // allChannels.hold()
#include "Machine/MachineConfig.h"  // config
#include "Protocol.h"     // drain_messages()
#include "string_util.h"  // split_prefix()

#include "HashFS.h"
#include "Driver/watchdog.h"  // feed_watchdog()

#include <charconv>

static Error localFSSize(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP720
    try {
        auto space      = stdfs::space(FluidPath { "", LocalFS });
        auto totalBytes = space.capacity;
        auto freeBytes  = space.available;
        auto usedBytes  = totalBytes - freeBytes;

        log_stream(out, parameter << "LocalFS  Total:" << formatBytes(localfs_size()) << " Used:" << formatBytes(usedBytes));
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        return Error::FsFailedMount;
    }
    return Error::Ok;
}

static Error formatLocalFS(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP710
    if (localfs_format(parameter)) {
        return Error::FsFailedFormat;
    }
    log_info("Local filesystem formatted to " << LocalFS.name);
    return Error::Ok;
}

static Error openFile(const Volume& fs, const char* parameter, Channel& out, InputFile*& theFile) {
    if (*parameter == '\0') {
        log_string(out, "Missing file name!");
        return Error::InvalidValue;
    }
    std::string path(parameter);
    if (path[0] != '/') {
        path = "/" + path;
    }

    try {
        theFile = new InputFile(fs, path.c_str());
    } catch (const ErrorException& ex) {
        log_error_to(out, ex.what());
        return ex.error();
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        return Error::FsFailedOpenFile;
    }
    return Error::Ok;
}

static Error showFile(const Volume& fs, const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP221
    if (notIdleOrAlarm()) {
        return Error::IdleError;
    }
    InputFile* theFile;
    Error      err;
    if ((err = openFile(fs, parameter, out, theFile)) != Error::Ok) {
        return err;
    }
    char  fileLine[255];
    Error res;
    while ((res = theFile->readLine(fileLine, 255)) == Error::Ok) {
        feed_watchdog();  // A large file takes longer than the watchdog timeout
        // We cannot use the 2-argument form of log_stream() here because
        // fileLine can be overwritten by readLine before the output
        // task has a chance to forward the line to the output channel.
        // The 3-argument form works because it copies the line to a
        // temporary string.
        log_stream(out, fileLine);
    }
    if (res != Error::Eof) {
        log_string(out, errorString(res));
    }
    delete theFile;
    return Error::Ok;
}

static Error showSDFile(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP221
    return showFile(SD, parameter, auth_level, out);
}
static Error showLocalFile(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    return showFile(LocalFS, parameter, auth_level, out);
}

// This is used by pendants to get partial file contents for preview.
//
// Runs in any state: while a job runs (from another channel) it is executed
// on the polling task, so the pendant can load the running job's .viz and
// scroll its G-code. During a job a request returns at most
// SHOWSOME_JOB_MAX lines, keeping each call short.
//
// The reply always carries "path" and "firstline" (also with "error"), so
// the receiver can tell which request it answers, and "eof": "1" when the
// end of the file was reached (or on error), "0" when there is more.
static const uint32_t SHOWSOME_JOB_MAX = 100;

// Sequential batches continue where the previous request for that file
// stopped instead of re-reading the file from the start. Two slots: a .viz
// and a G-code text preview are often loaded alternately.
struct ShowSomeResume {
    std::string path;
    uint32_t    line = 0;
    size_t      pos = 0, size = 0;
};
static ShowSomeResume ss_slot[2];
static int            ss_next = 0;

static Error fileShowSome(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    if (!parameter || !*parameter) {
        log_error_to(out, "Missing argument");
        return Error::InvalidValue;
    }

    std::string_view args(parameter);

    uint32_t firstline = 0;
    uint32_t lastline  = 0;

    std::string_view line_range;
    // Syntax: firstline:lastline,filename  or lastline,filename
    string_util::split_prefix(args, line_range, ',');
    if (line_range.empty() || args.empty()) {
        log_error_to(out, "Invalid syntax");
        return Error::InvalidValue;
    }

    std::string_view first;
    string_util::split_prefix(line_range, first, ':');
    if (line_range.empty()) {
        firstline = 0;
        std::from_chars(first.data(), first.data() + first.length(), lastline);
    } else {
        std::from_chars(first.data(), first.data() + first.length(), firstline);
        std::from_chars(line_range.data(), line_range.data() + line_range.length(), lastline);
    }
    if (lastline < firstline) {
        log_error_to(out, "Last line is less than first line");
        return Error::InvalidValue;
    }
    if (Job::active() && lastline - firstline > SHOWSOME_JOB_MAX) {
        lastline = firstline + SHOWSOME_JOB_MAX;
    }

    std::string fn(args);
    const char* error = "";
    bool        eof   = false;

    JSONencoder j(&out, "FileLines");  // Encapsulated JSON
    j.begin();
    j.begin_array("file_lines");

    InputFile* theFile = nullptr;
    try {
        theFile = new InputFile(SD, (fn[0] == '/' ? fn : "/" + fn).c_str());
    } catch (...) {
        theFile = nullptr;
    }
    if (!theFile) {
        error = "Cannot open file";
    } else {
        const size_t fsize   = theFile->size();
        uint32_t     linenum = 0;
        int          slot    = -1;
        for (int i = 0; i < 2; ++i) {
            if (ss_slot[i].line > 0 && ss_slot[i].path == fn && ss_slot[i].size == fsize && firstline >= ss_slot[i].line) {
                slot = i;
            }
        }
        if (slot >= 0) {
            theFile->set_position(ss_slot[slot].pos);
            linenum = ss_slot[slot].line;
        } else {
            slot    = ss_next;
            ss_next = 1 - ss_next;
        }
        // Lines longer than the buffer are cut, not an error: one long
        // comment must not hide the rest of the file.
        char fileLine[256];
        for (; linenum < lastline; ++linenum) {
            size_t len = 0;
            int    c   = -1;
            bool   got = false;
            for (;;) {
                char ch;  // read(buf,1): read() returns bytes >= 0x80 as negative (EOF)
                if (theFile->read(&ch, 1) != 1) {
                    c = -1;
                    break;
                }
                c   = static_cast<uint8_t>(ch);
                got = true;
                if (c == '\r') {
                    continue;
                }
                if (c == '\n') {
                    break;
                }
                if (len < sizeof(fileLine) - 1) {
                    fileLine[len++] = c;
                }
            }
            fileLine[len] = '\0';
            if (theFile->read_failed()) {
                error = errorString(Error::FsFailedRead);
                break;
            }
            if (!got) {
                eof = true;
                break;
            }
            if ((linenum & 63) == 0) {
                feed_watchdog();  // Skipping to a late firstline reads the file from the start
            }
            if (linenum >= firstline) {
                j.string(fileLine);
            }
            if (c < 0) {  // last line had no newline
                ++linenum;
                eof = true;
                break;
            }
        }
        if (!eof && !*error && theFile->position() >= fsize) {
            eof = true;
        }
        ss_slot[slot].path = fn;
        ss_slot[slot].line = linenum;
        ss_slot[slot].pos  = theFile->position();
        ss_slot[slot].size = fsize;
        delete theFile;
    }
    j.end_array();
    if (*error) {
        j.member("error", error);
    }
    j.member("path", fn.c_str());
    j.member("firstline", firstline);
    j.member("eof", (eof || *error) ? "1" : "0");

    j.end();
    return Error::Ok;
}

// Can be used by installers to check the version of files
static Error fileShowHash(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    if (notIdleOrAlarm()) {
        return Error::IdleError;
    }
    if (!parameter || !*parameter) {
        log_error_to(out, "Missing argument");
        return Error::InvalidValue;
    }

    std::string hash = HashFS::hash(parameter);
    replace_string_in_place(hash, "\"", "");
    JSONencoder j(&out, "FileHash");  // Encapsulated JSON
    j.begin();
    j.begin_member_object("signature");
    j.member("algorithm", "SHA2-256");
    j.member("value", hash);
    j.end_object();
    j.member("path", parameter);
    j.end();

    return Error::Ok;
}

static Error fileSendJson(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    if (notIdleOrAlarm()) {
        return Error::IdleError;
    }
    if (!parameter || !*parameter) {
        log_error_to(out, "Missing argument");
        return Error::InvalidValue;
    }

    std::string fn(parameter);

    if (fn.empty()) {
        log_error_to(out, "Invalid syntax");
        return Error::InvalidValue;
    }

    const char* status = "ok";

    JSONencoder j(&out, "FileContents");  // Encapsulated JSON
    j.begin();
    j.member("cmd", "$File/SendJSON");
    j.member("argument", parameter);

    InputFile* theFile;
    Error      err = Error::Ok;
    if ((err = openFile(LocalFS, fn.c_str(), out, theFile)) != Error::Ok) {
        err    = Error::FsFailedOpenFile;
        status = "Cannot open file";
    } else {
        j.begin_member("result");

        char fileLine[101];
        int  len;

        while ((len = theFile->read(fileLine, 100)) > 0) {
            feed_watchdog();
            fileLine[len] = '\0';
            // std::string s(fileLine);
            //                replace_string_in_place(s, "\n", "");
            j.verbatim(fileLine);
        }
        delete theFile;
        if (len < 0) {
            status = "File read failed";
            err    = Error::FsFailedRead;
        }
    }
    j.member("status", status);
    j.end();

    return err;
}

static Error runFile(const Volume& fs, const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    Error err;
    if (state_is(State::Alarm) || state_is(State::Critical) || state_is(State::ConfigAlarm)) {
        log_string(out, "Alarm");
        return Error::IdleError;
    }
    // A file run from inside a job (an SD file with "$SD/Run=...") keeps its
    // reply until the inner file is done, so the outer file waits for it.
    // Started from a WebUI / pendant / terminal it is answered now: a deferred
    // reply would block every further command line from that channel for the
    // whole job (Z adjust, $Job/..., $Pendant/...) - only realtime keys got
    // through.
    const bool nested = Job::active();
    Channel*   ack    = nested ? Job::dispatch_channel : nullptr;
    Job::save();
    InputFile* theFile;
    if ((err = openFile(fs, parameter, out, theFile)) != Error::Ok) {
        Job::restore();
        return err;
    }
    // `out` is the right channel for leader/diagnostic routing (passed as
    // out_channel below), but NOT necessarily the channel actually waiting
    // on this command's reply: when $SD/Run is itself a job's own line (an
    // SD file that contains "$SD/Run=..."), `out` is that outer job's
    // leader, not the inner job source whose processing ref this dispatch
    // holds. Job::dispatch_channel is that one -- see its declaration and
    // FluidNC issue #1862.
    // A user macro (MacroLib.h) runs like a file, but is not a job to preview
    // on the pendant or to recover.
    const bool isMacro = macrolib_is_macro_path(theFile->path());
    // dpCREATOR: a job while the position is not trusted (DpcPosition.h).
    // Macros, and a file run from inside a job, still run.
    if (!isMacro && !nested && !DpcPosition::job_allowed(out)) {
        delete theFile;
        Job::restore();
        return Error::PositionLost;
    }
    // R3.1: a job starts only prepared, with every check passed again now
    // (VizGenerator.cpp, JobCheck.h). Run on an unprepared file prepares it.
    if (!isMacro && !nested) {
        Error gate = viz_run_gate(theFile->path(), out);
        if (gate != Error::Ok) {
            delete theFile;
            Job::restore();
            return gate;
        }
    }
    if (!isMacro) {
        viz_job_started(theFile->path());           // preview for the pendant / WebUI if it has none yet
        recov_job_start(theFile, theFile->path());  // job recovery: record its progress
    }
    Job::nest(theFile, &out, ack);

    return nested ? Error::Deferred : Error::Ok;
}

static Error runSDFile(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP220
    return runFile(SD, parameter, auth_level, out);
}

// Used by js/controls.js
static Error runLocalFile(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP700
    return runFile(LocalFS, parameter, auth_level, out);
}

// File changes wait for the end of a job (FilesLock.h). The commands' own
// state checks already refuse them while moving; this also covers a job that
// is active while the state reads Idle (waiting for the pendant to confirm,
// between lines).
static bool refuse_while_job(Channel& out) {
    if (files_locked()) {
        log_error_to(out, FILES_LOCKED_MSG);
        return true;
    }
    return false;
}

static Error deleteObject(const Volume& fs, const char* name, Channel& out) {
    std::error_code ec;
    if (refuse_while_job(out)) {
        return Error::IdleError;
    }

    if (!name || !*name || (strcmp(name, "/") == 0)) {
        // Disallow deleting everything
        log_error_to(out, "Will not delete everything");
        return Error::InvalidValue;
    }
    if (&fs == &SD && file_protected(name)) {
        log_error_to(out, FILE_PROTECTED_MSG);
        return Error::IdleError;
    }
    try {
        FluidPath fpath { name, fs };
        if (stdfs::is_directory(fpath)) {
            // remove_all() walks the whole tree internally with no place to
            // feed the watchdog, and a big directory takes a long time.
            WatchdogSuspend wdt_off;
            stdfs::remove_all(fpath);
        } else {
            stdfs::remove(fpath);
        }
        HashFS::delete_file(fpath);
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        return Error::FsFailedDelFile;
    }

    return Error::Ok;
}

static Error deleteSDObject(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP215
    return deleteObject(SD, parameter, out);
}

static Error deleteLocalFile(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    return deleteObject(LocalFS, parameter, out);
}

static Error listFilesystem(const Volume& fs, const char* value, AuthenticationLevel auth_level, Channel& out) {
    try {
        FluidPath fpath { value, fs };
        auto      iter  = stdfs::recursive_directory_iterator { fpath };
        auto      space = stdfs::space(fpath);
        for (auto const& dir_entry : iter) {
            // This walks the whole tree, and a card that has been in a Mac or a
            // Windows box carries an index directory - .Spotlight-V100,
            // System Volume Information - holding thousands of entries.  The
            // walk then runs for long enough to trip the task watchdog and
            // reboot the board, which is not an obvious consequence of asking
            // for a file listing.
            feed_watchdog();
            if (dir_entry.is_directory()) {
                log_stream(out, "[DIR:" << std::string(iter.depth(), ' ') << dir_entry.path().filename().string());
            } else {
                log_stream(out,
                           "[FILE: " << std::string(iter.depth(), ' ') << dir_entry.path().filename().string()
                                     << "|SIZE:" << dir_entry.file_size());
            }
        }
        auto totalBytes = space.capacity;
        auto freeBytes  = space.available;
        auto usedBytes  = totalBytes - freeBytes;
        log_stream(out,
                   "[" << fpath.string() << " Free:" << formatBytes(freeBytes) << " Used:" << formatBytes(usedBytes)
                       << " Total:" << formatBytes(totalBytes));
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        return Error::FsFailedMount;
    }

    return Error::Ok;
}

static Error listSDFiles(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP210
    return listFilesystem(SD, parameter, auth_level, out);
}

static Error listLocalFiles(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
    return listFilesystem(LocalFS, parameter, auth_level, out);
}

static Error listFilesystemJSON(const Volume& fs, const char* value, AuthenticationLevel auth_level, Channel& out) {
    try {
        FluidPath fpath { value, fs };
        auto      space = stdfs::space(fpath);
        auto      iter  = stdfs::directory_iterator { fpath };

        JSONencoder j(&out);
        j.begin();

        j.begin_array("files");
        for (auto const& dir_entry : iter) {
            feed_watchdog();  // See listFilesystem() - index directories can be huge
            j.begin_object();
            j.member("name", dir_entry.path().filename().string());
            j.member("size", dir_entry.is_directory() ? -1 : dir_entry.file_size());
            j.end_object();
        }
        j.end_array();

        auto totalBytes = space.capacity;
        auto freeBytes  = space.available;
        auto usedBytes  = totalBytes - freeBytes;

        j.member("path", value);
        j.member("total", formatBytes(totalBytes));
        j.member("used", formatBytes(usedBytes + 1));

        uint32_t percent = totalBytes ? (usedBytes * 100) / totalBytes : 100;

        j.member("occupation", percent);
        j.end();
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        return Error::FsFailedMount;
    }
    return Error::Ok;
}

static Error listSDFilesJSON(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP210
    return listFilesystemJSON(SD, parameter, auth_level, out);
}

static Error listLocalFilesJSON(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
    return listFilesystemJSON(LocalFS, parameter, auth_level, out);
}

// This is used by pendants to get lists of GCode files
static Error listGCodeFiles(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
    const char* error = "";

    JSONencoder j(&out, "FilesList");  // Encapsulated JSON

    std::error_code ec;

    FluidPath fpath { parameter, SD, ec };
    if (ec) {
        error = "No volume";
    }

    j.begin();

    j.begin_array("files");
    if (!*error) {  // Array is empty for failure to open the volume
        auto iter = stdfs::directory_iterator { fpath, ec };
        if (ec) {
            // Array is empty for failure to open the path
            error = "Bad path";
        } else {
            for (auto const& dir_entry : iter) {
                feed_watchdog();  // See listFilesystem() - index directories can be huge
                auto fn     = dir_entry.path().filename();
                auto is_dir = dir_entry.is_directory();
                if (out.is_visible(fn.stem().string(), fn.extension().string(), is_dir)) {
                    j.begin_object();
                    j.member("name", dir_entry.path().filename().string());
                    j.member("size", is_dir ? -1 : dir_entry.file_size());
                    j.end_object();
                }
            }
        }
    }
    j.end_array();

    j.member("path", parameter);
    if (*error) {
        j.member("error", error);
    }

#if 0
        // Don't include summary information because it can take a long
        // time to calculate for large volumes
        auto space = stdfs::space(fpath, ec);
        if (!ec) {
            auto totalBytes = space.capacity;
            auto freeBytes  = space.available;
            auto usedBytes  = totalBytes - freeBytes;

            j.member("total", formatBytes(totalBytes));
            j.member("used", formatBytes(usedBytes + 1));

            uint32_t percent = totalBytes ? (usedBytes * 100) / totalBytes : 100;

            j.member("occupation", percent);
        }
#endif
    j.end();
    return Error::Ok;
}

static Error renameObject(const Volume& fs, const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    if (!parameter || *parameter == '\0') {
        return Error::InvalidValue;
    }
    if (refuse_while_job(out)) {
        return Error::IdleError;
    }
    std::string_view opath(parameter);
    std::string_view ipath;
    string_util::split_prefix(opath, ipath, '>');
    if (opath.empty()) {
        return Error::InvalidValue;
    }
    if (&fs == &SD && (file_protected(std::string(ipath)) || file_protected(std::string(opath)))) {
        log_error_to(out, FILE_PROTECTED_MSG);
        return Error::IdleError;
    }
    try {
        FluidPath inPath { ipath, fs };
        FluidPath outPath { opath, fs };
        std::filesystem::rename(inPath, outPath);
        HashFS::rename_file(inPath, outPath, true);
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        return Error::FsFailedRenameFile;
    }
    return Error::Ok;
}
static Error renameSDObject(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    return renameObject(SD, parameter, auth_level, out);
}
static Error renameLocalObject(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    return renameObject(LocalFS, parameter, auth_level, out);
}

static Error copyFile(const Volume& ifs, const char* ipath, const Volume& ofs, const char* opath, Channel& out) {  // No ESP command
    if (refuse_while_job(out)) {
        return Error::IdleError;
    }
    std::filesystem::path filepath;
    bool                  readFailed = false;
    try {
        FileStream outFile { opath, "w", ofs };
        FileStream inFile { ipath, "r", ifs };
        uint8_t    buf[512];
        int        len;  // read() returns -1 on an error, which must not become a huge size_t
        while ((len = inFile.read(buf, 512)) > 0) {
            feed_watchdog();
            outFile.write(buf, len);
        }
        filepath = outFile.fpath();
        if (len < 0) {
            log_error_to(out, "Cannot read file " << ipath);
            readFailed = true;
        }
    } catch (const ErrorException& err) {
        log_error_to(out, "Cannot create file " << opath);
        return err.error();
    }
    // Rehash after outFile goes out of scope
    HashFS::rehash_file(filepath);
    return readFailed ? Error::FsFailedRead : Error::Ok;
}
static Error copyDir(const Volume& ifs, const std::string_view iDir, const Volume& ofs, const std::string_view oDir, Channel& out) {  // No ESP command
    std::error_code ec;

    {  // Block to manage scope of outDir
        FluidPath outDir { oDir, ofs, ec };
        if (ec) {
            log_error_to(out, "Cannot mount " << SD.name);
            return Error::FsFailedMount;
        }

        if (outDir.hasTail()) {
            stdfs::create_directory(outDir, ec);
            if (ec) {
                log_error_to(out, "Cannot create " << oDir << " on " << ofs.name);
                return Error::FsFailedOpenDir;
            }
        }
    }

    FluidPath fpath { iDir, ifs, ec };
    if (ec) {
        log_error_to(out, "Cannot open " << iDir << " on " << ifs.name);
        return Error::FsFailedMount;
    }

    auto iter = stdfs::directory_iterator { fpath, ec };
    if (ec) {
        log_error_to(out, fpath << " " << ec.message());
        return Error::FsFailedMount;
    }
    Error err = Error::Ok;
    for (auto const& dir_entry : iter) {
        feed_watchdog();
        if (dir_entry.is_directory()) {
            log_error_to(out, "Not handling localfs subdirectories");
        } else {
            std::string opath(oDir);

            std::string fn = dir_entry.path().filename().string();
            if (oDir.empty() && oDir[oDir.length() - 1] != '/') {
                opath += "/";
            }
            opath += fn;
            std::string ipath(iDir);
            if (iDir.empty() && iDir[iDir.length() - 1] != '/') {
                ipath += "/";
            }
            ipath += fn;
            log_info_to(out, "/" << ifs.name << ipath << " -> /" << ofs.name << opath);
            auto err1 = copyFile(ifs, ipath.c_str(), ofs, opath.c_str(), out);
            if (err1 != Error::Ok) {
                err = err1;
            }
        }
    }
    return err;
}
static Error showLocalFSHashes(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    for (const auto& [name, hash] : HashFS::localFsHashes) {
        log_info_to(out, name << ": " << hash);
    }
    return Error::Ok;
}

static Error backupLocalFS(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
    return copyDir(LocalFS, "/", SD, "/localfs_copy", out);
}
static Error restoreLocalFS(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
    return copyDir(SD, "/localfs_copy", LocalFS, "/", out);
}
static Error migrateLocalFS(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // No ESP command
    const char* newfs = parameter && *parameter ? parameter : "littlefs";
    if (strcmp(newfs, LocalFS.name) == 0) {
        log_error_to(out, "localfs format is already " << newfs);
        return Error::InvalidValue;
    }
    log_info("Backing up local filesystem contents to SD");
    Error err = copyDir(LocalFS, "/", SD, "/localfs_copy", out);
    if (err != Error::Ok) {
        return err;
    }
    log_info("Reformatting local filesystem to " << newfs);
    if (localfs_format(newfs)) {
        return Error::FsFailedFormat;
    }
    log_info("Restoring local filesystem contents");
    return copyDir(SD, "/localfs_copy", LocalFS, "/", out);
}

// Used by js/files.js
static Error showSDStatus(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP200
    try {
        FluidPath path { "/", SD };
    } catch (std::filesystem::filesystem_error const& ex) {
        log_error_to(out, ex.what());
        if (sd_card_hung()) {
            // It is there, but stuck: looking again does not help, a power-off
            // does - unless something keeps feeding the board while the 24 V
            // is off (USB, or a separately powered device on a UART)
            log_info_to(out, "SD card: it answers but does not start - switch the R3 off for 10 s, with nothing else powering it");
        }
        log_string(out, "No SD card detected");  // js/files.js reads this line
        return Error::FsFailedMount;
    }
    log_string(out, "SD card detected");
    return Error::Ok;
}

// dpCREATOR: $SD/Mount - look for a card again after "SD card: none" (no
// card-detect pin on the R3, so a card put in later is not noticed). The check
// runs in the background; its result comes as [MSG:INFO: SD card: found|none].
static Error mountSD(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    if (!sd_check_async()) {
        log_string(out, "No SD card in the config");
        return Error::FsFailedMount;
    }
    log_string(out, "SD card: checking");
    return Error::Ok;
}

extern TaskHandle_t pollingTask;

// An XMODEM upload that will not be received: cancel it (CAN twice - the
// protocol ignores a single one, and a sender may not cancel at all) and throw
// away whatever it still sends on this channel until it stops. Read as lines,
// the text inside its packets ran as commands (bench, 21 Dec 2026: a job file
// sent after a refused $Xmodem/Receive moved the machine).
static void xmodem_refuse(Channel& out, const char* why) {
    out.write(0x18);
    out.write(0x18);
    out.discard_input(Channel::XMODEM_QUIET_MS, why);
}

static Error xmodem_receive(const char* value, AuthenticationLevel auth_level, Channel& out) {
    if (!value || !*value) {
        value = "uploaded";
    }
    if (xTaskGetCurrentTaskHandle() == pollingTask) {
        // run inline by the polling task (a job is active): it would stop
        // servicing every other channel for the whole transfer
        xmodem_refuse(out, "Xmodem/Receive refused");
        log_info("Xmodem/Receive: not while a job runs");
        return Error::AnotherInterfaceBusy;
    }
    // The same file rules as WebUI / WebDAV uploads (FilesLock.h)
    if (files_locked()) {
        xmodem_refuse(out, "Xmodem/Receive refused");
        log_info(FILES_LOCKED_MSG);
        return Error::IdleError;
    }
    if (file_protected(value)) {
        xmodem_refuse(out, "Xmodem/Receive refused");
        log_info(FILE_PROTECTED_MSG);
        return Error::IdleError;
    }
    FileStream* outfile;
    try {
        outfile = new FileStream(value, "w");
    } catch (...) {
        xmodem_refuse(out, "Xmodem/Receive refused");
        log_info("Cannot open " << value);
        return Error::UploadFailed;
    }
    // Only this channel is taken over: it is not polled for input and gets no
    // broadcasts or log text until the transfer ends. The other channels (the
    // pendant, the WebUI, telnet) keep being serviced by the polling task -
    // realtime characters and status reports at once, command lines when this
    // command has finished. (This runs on the protocol task, not the polling
    // task, so the polling loop keeps going.)
    allChannels.hold(&out);
    bool oldCr = out.setCr(false);
    delay_ms(1000);  // also lets a write to this channel already under way finish
    int len = xmodemReceive(&out, outfile);
    out.setCr(oldCr);
    allChannels.hold(nullptr);
    if (len >= 0) {
        log_info("Received " << len << " bytes to file " << outfile->path());
    } else if (len == -6) {
        log_info("Reception failed: not enough free space on the target filesystem");
    } else {
        log_info("Reception failed or was canceled");
    }
    if (len < 0) {
        // The sender may go on sending (a cancel it did not take, retries)
        out.discard_input(Channel::XMODEM_QUIET_MS, "Xmodem/Receive failed");
    }
    std::filesystem::path fname = outfile->fpath();
    delete outfile;
    if (len < 0) {
        // Don't leave a truncated, incomplete file behind - especially
        // important for the not-enough-space case, where leaving the
        // partial file around would eat into the free space a retry needs.
        std::error_code ec;
        stdfs::remove(fname, ec);
        HashFS::delete_file(fname);
    } else {
        HashFS::rehash_file(fname);
    }

    return len < 0 ? Error::UploadFailed : Error::Ok;
}

static Error xmodem_send(const char* value, AuthenticationLevel auth_level, Channel& out) {
    if (!value || !*value) {
        value = "config.yaml";
    }
    FileStream* infile;
    try {
        infile = new FileStream(value, "r");
    } catch (...) {
        out.write(0x04);  // XModem EOT
        log_info("Cannot open " << value);
        return Error::DownloadFailed;
    }
    bool oldCr = out.setCr(false);
    log_info("Sending " << value << " via XModem");
    drain_messages();       // that line goes out before the transfer starts
    allChannels.hold(&out);  // as for Receive: the ACKs are not read as input, no text into the transfer
    int len = xmodemTransmit(&out, infile);
    allChannels.hold(nullptr);
    out.setCr(oldCr);
    delete infile;
    if (len >= 0) {
        log_info("Sent " << len << " bytes");
    } else {
        log_info("Sending failed or was canceled");
    }
    return len < 0 ? Error::DownloadFailed : Error::Ok;
}

static Error restart(const char* parameter, AuthenticationLevel auth_level, Channel& out) {
    if (config && config->_userOutputs && config->_userOutputs->keptOn() >= 0) {
        log_error_to(out, "Not restarted: output " << config->_userOutputs->keptOn() << " (keep_on) holds the work and would go off. Switch it off first");
        return Error::IdleError;
    }
    log_info("Restarting");
    protocol_send_event(&fullResetEvent);
    return Error::Ok;
}

void make_file_commands() {
    new WebCommand(NULL, WEBCMD, WU, "ESP720", "LocalFS/Size", localFSSize);
    new WebCommand("FORMAT", WEBCMD, WA, "ESP710", "LocalFS/Format", formatLocalFS);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Show", showLocalFile);
    new WebCommand("path", WEBCMD, WU, "ESP700", "LocalFS/Run", runLocalFile, nullptr);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/List", listLocalFiles, allowConfigStates);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/ListJSON", listLocalFilesJSON, allowConfigStates);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Delete", deleteLocalFile, allowConfigStates);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Rename", renameLocalObject, allowConfigStates);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Backup", backupLocalFS);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Restore", restoreLocalFS);
    new WebCommand("path", WEBCMD, WU, NULL, "LocalFS/Migrate", migrateLocalFS);
    new WebCommand(NULL, WEBCMD, WU, NULL, "LocalFS/Hashes", showLocalFSHashes);

    new WebCommand("path", WEBCMD, WU, NULL, "File/SendJSON", fileSendJson);
    new WebReportCommand("path", WEBCMD, WU, NULL, "File/ShowSome", fileShowSome);  // any state; reads only
    new WebCommand("path", WEBCMD, WU, NULL, "File/ShowHash", fileShowHash);
    new WebCommand("path", WEBCMD, WU, "ESP221", "SD/Show", showSDFile);
    new WebCommand("path", WEBCMD, WU, "ESP220", "SD/Run", runSDFile, nullptr);
    new WebCommand("file_or_directory_path", WEBCMD, WU, "ESP215", "SD/Delete", deleteSDObject);
    new WebCommand("path", WEBCMD, WU, NULL, "SD/Rename", renameSDObject);
    new WebCommand(NULL, WEBCMD, WU, "ESP210", "SD/List", listSDFiles);
    new WebCommand("path", WEBCMD, WU, NULL, "SD/ListJSON", listSDFilesJSON);
    new WebCommand(NULL, WEBCMD, WU, "ESP200", "SD/Status", showSDStatus);
    new WebReportCommand(NULL, WEBCMD, WU, NULL, "SD/Mount", mountSD);  // any state, also during a job: it only starts a task
    new WebCommand("path", WEBCMD, WU, NULL, "Files/ListGCode", listGCodeFiles);
    new UserCommand("XR", "Xmodem/Receive", xmodem_receive, allowConfigStates);
    new UserCommand("XS", "Xmodem/Send", xmodem_send, allowConfigStates);

    new WebCommand("RESTART", WEBCMD, WA, NULL, "Bye", restart);
}
