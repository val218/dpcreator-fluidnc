// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// WebUI files from a signed .tar (handover 02 B5, DPC-UP/1 dev_type 0, hw
// "webui-full" on R3 / ESP32-S3 builds, "webui-lite" on WROOM-32 builds, each
// only its own, DPC_WEBUI_HW in FwUpdate.h): unpacked to /webui.new/ as it arrives (the tar itself is never
// stored, so a small flash has room), its sha256 and signature checked at the
// end, and only then swapped in: each file it brings replaces the one of the
// same name, which goes to /webui.old/ (one step back: $DPC/WebUI/Rollback).
// Files the .tar does not bring (legacy.html.gz, studio.html, the user's own)
// are left alone. Record: /dpc/webui.json {"version":..,"previous":..}.
#include "DpcUpdate.h"
#include "DpcUpSender.h"

#include "FluidPath.h"
#include "FwUpdate.h"
#include "HashFS.h"
#include "Logging.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace DpcUpdate {
    namespace {
        const char* NEW_DIR = "/webui.new";
        const char* OLD_DIR = "/webui.old";
        const char* RECORD  = "/dpc/webui.json";

        FluidPath local(const std::string& p) {
            std::error_code ec;  // never throws (an upload handler)
            return FluidPath { p, LocalFS, ec };
        }

        std::string readRecord(const char* key) {
            std::error_code ec;
            FluidPath       p { RECORD, LocalFS, ec };
            if (ec) {
                return "";
            }
            FILE* f = fopen(p.c_str(), "r");
            if (!f) {
                return "";
            }
            char   b[256];
            size_t n = fread(b, 1, sizeof(b) - 1, f);
            fclose(f);
            b[n]           = 0;
            std::string s  = b, k = std::string("\"") + key + "\":\"";
            size_t      at = s.find(k);
            if (at == std::string::npos) {
                return "";
            }
            at += k.size();
            return s.substr(at, s.find('"', at) - at);
        }
        void writeRecord(const std::string& version, const std::string& previous) {
            std::error_code ec;
            stdfs::create_directories(local("/dpc"), ec);
            FILE* f = fopen(local(RECORD).c_str(), "w");
            if (f) {
                std::string s = "{\"version\":\"" + version + "\",\"previous\":\"" + previous + "\"}\n";
                fwrite(s.data(), 1, s.size(), f);
                fclose(f);
            }
        }

        bool safeName(const std::string& n) {
            if (n.empty() || n[0] == '/' || n.find("..") != std::string::npos || n.find('\\') != std::string::npos) {
                return false;
            }
            for (char c : n) {
                if ((unsigned char)c < 0x20) {
                    return false;
                }
            }
            return true;
        }

        // the files under dir, relative names (one level of folders is enough for the WebUI)
        void listFiles(const FluidPath& dir, const std::string& rel, std::vector<std::string>& out) {
            std::error_code ec;
            for (auto it = stdfs::directory_iterator(dir / rel, ec); !ec && it != stdfs::directory_iterator(); it.increment(ec)) {
                std::string name = rel.empty() ? it->path().filename().string() : rel + "/" + it->path().filename().string();
                if (it->is_directory(ec)) {
                    listFiles(dir, name, out);
                } else {
                    out.push_back(name);
                }
            }
        }

        // move every file of `from` into the root; what it replaces goes to `backup` (if given)
        bool moveIn(const char* from, const char* backup, std::string& err) {
            FluidPath                root = local("/");
            FluidPath                src  = local(from);
            std::vector<std::string> files;
            listFiles(src, "", files);
            std::error_code ec;
            for (auto& f : files) {
                FluidPath target = root;
                target /= f;
                if (backup && stdfs::exists(target, ec)) {
                    FluidPath b = local(backup);
                    b /= f;
                    stdfs::create_directories(b.parent_path(), ec);
                    stdfs::rename(target, b, ec);
                    if (ec) {
                        err = "can't move " + f + " aside";
                        return false;
                    }
                    HashFS::delete_file(target, false);
                } else if (stdfs::exists(target, ec)) {
                    stdfs::remove(target, ec);
                    HashFS::delete_file(target, false);
                }
                stdfs::create_directories(target.parent_path(), ec);
                FluidPath s = src;
                s /= f;
                stdfs::rename(s, target, ec);
                if (ec) {
                    err = "can't put " + f + " in place";
                    return false;
                }
                HashFS::rehash_file(target, false);
            }
            HashFS::report_change();
            stdfs::remove_all(src, ec);
            return true;
        }
    }  // namespace

    struct WebuiInstall {
        DpcUp::Sha256 h;
        uint8_t       hdr[512];
        size_t        hdrLen = 0;
        uint64_t      left = 0, pad = 0;  // bytes of the current file still to come, then padding
        FILE*         f = nullptr;
        bool          ended = false;
        size_t        files = 0;
    };

    std::string webuiVersion() {
        std::string v = readRecord("version");
        return v.empty() ? "-" : v;
    }

    WebuiInstall* webuiBegin(std::string& err) {
        if (busy()) {
            err = "an update runs";
            return nullptr;
        }
        std::error_code ec;
        FluidPath       d = local(NEW_DIR);
        stdfs::remove_all(d, ec);
        ec.clear();
        stdfs::create_directories(d, ec);
        if (ec) {
            err = "can't create " + std::string(NEW_DIR);
            return nullptr;
        }
        return new WebuiInstall();
    }

    static bool header(WebuiInstall* w, std::string& err) {
        const uint8_t* h = w->hdr;
        bool           zero = true;
        for (int i = 0; i < 512; i++) {
            zero &= h[i] == 0;
        }
        if (zero) {
            w->ended = true;  // end of the archive
            return true;
        }
        unsigned sum = 0;
        for (int i = 0; i < 512; i++) {
            sum += i >= 148 && i < 156 ? ' ' : h[i];
        }
        unsigned stored = (unsigned)strtoul(std::string((const char*)h + 148, 8).c_str(), nullptr, 8);
        if (stored != sum) {
            err = "not a .tar file (header checksum)";
            return false;
        }
        std::string name((const char*)h, strnlen((const char*)h, 100));
        if (!memcmp(h + 257, "ustar", 5) && h[345]) {
            name = std::string((const char*)h + 345, strnlen((const char*)h + 345, 155)) + "/" + name;
        }
        while (name.compare(0, 2, "./") == 0) {
            name.erase(0, 2);
        }
        uint64_t size = strtoull(std::string((const char*)h + 124, 12).c_str(), nullptr, 8);
        char     type = (char)h[156];
        w->left       = size;
        w->pad        = (512 - size % 512) % 512;
        if (type == '5' || name.empty() || name.back() == '/') {
            return true;  // a folder: made with its files
        }
        if (type != '0' && type != 0) {
            return true;  // links, pax headers...: their data is skipped
        }
        if (!safeName(name)) {
            err = "a file name in the .tar is not allowed: " + name;
            return false;
        }
        FluidPath p = local(NEW_DIR);
        p /= name;
        std::error_code ec;
        stdfs::create_directories(p.parent_path(), ec);
        auto sp = stdfs::space(p.parent_path(), ec);
        if (ec || sp.available < size + 64 * 1024) {  // LittleFS running full is a panic
            err = "not enough room on the local flash for " + name;
            return false;
        }
        w->f = fopen(p.c_str(), "wb");
        if (!w->f) {
            err = "can't create " + name;
            return false;
        }
        w->files++;
        if (!size) {
            fclose(w->f);
            w->f = nullptr;
        }
        return true;
    }

    bool webuiWrite(WebuiInstall* w, const uint8_t* p, size_t n, std::string& err) {
        w->h.update(p, n);
        while (n) {
            if (w->ended) {
                return true;  // trailing zero blocks
            }
            if (w->left) {
                size_t k = n < w->left ? n : (size_t)w->left;
                if (w->f && fwrite(p, 1, k, w->f) != k) {
                    err = "write failed";
                    return false;
                }
                w->left -= k, p += k, n -= k;
                if (!w->left && w->f) {
                    fclose(w->f);
                    w->f = nullptr;
                }
                continue;
            }
            if (w->pad) {
                size_t k = n < w->pad ? n : (size_t)w->pad;
                w->pad -= k, p += k, n -= k;
                continue;
            }
            size_t k = 512 - w->hdrLen < n ? 512 - w->hdrLen : n;
            memcpy(w->hdr + w->hdrLen, p, k);
            w->hdrLen += k, p += k, n -= k;
            if (w->hdrLen == 512) {
                w->hdrLen = 0;
                if (!header(w, err)) {
                    return false;
                }
            }
        }
        return true;
    }

    void webuiAbort(WebuiInstall* w) {
        if (!w) {
            return;
        }
        if (w->f) {
            fclose(w->f);
        }
        std::error_code ec;
        stdfs::remove_all(local(NEW_DIR), ec);
        delete w;
    }

    bool webuiEnd(WebuiInstall* w, const std::string& sha256hex, const std::string& sigText, const std::string& version, const std::string& hw,
                  std::string& err) {
        uint8_t sha[32];
        w->h.finish(sha);
        std::string want, sig;
        if (!hw.empty() && hw != DPC_WEBUI_HW) {
            err = "this package is for " + hw + ", this board takes " DPC_WEBUI_HW;
        } else if (w->left || w->f) {
            err = "the .tar arrived incomplete";
        } else if (!w->files) {
            err = "no files in the .tar";
        } else if (!DpcUp::unhex(sha256hex, want) || want.size() != 32 || memcmp(want.data(), sha, 32)) {
            err = "sha256 does not match the file";
        } else if (!FwUpdate::version_ok(version, webuiVersion(), err)) {
            // err says why: not a version, or older than the installed one
        } else if (!decodeSig(sigText, sig) || !sigOk(0, DPC_WEBUI_HW, sha, version, sig)) {
            err = "not signed by dpCREATOR";
        }
        if (!err.empty()) {
            webuiAbort(w);
            return false;
        }
        size_t files = w->files;
        delete w;
        std::error_code ec;
        stdfs::remove_all(local(OLD_DIR), ec);
        std::string previous = webuiVersion();
        if (!moveIn(NEW_DIR, OLD_DIR, err)) {
            return false;
        }
        writeRecord(version, previous);
        log_info("WebUI files " << version << " installed (" << files << " files; the replaced ones are in " << OLD_DIR << ")");
        return true;
    }

    bool webuiRollback(std::string& err) {
        std::vector<std::string> files;
        listFiles(local(OLD_DIR), "", files);
        if (files.empty()) {
            err = "nothing to go back to";
            return false;
        }
        std::string previous = readRecord("previous");
        if (!moveIn(OLD_DIR, nullptr, err)) {
            return false;
        }
        writeRecord(previous.empty() || previous == "-" ? "-" : previous, "-");
        return true;
    }
}  // namespace DpcUpdate
