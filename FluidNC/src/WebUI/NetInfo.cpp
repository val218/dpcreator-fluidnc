// Copyright (c) 2026 dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Builds without Wi-Fi (DPC_WIRED_ONLY): what WifiConfig.cpp answers besides
// Wi-Fi itself, with the same text: $Firmware/Info (ESP800, the first thing
// WebUIs ask for) and $System/IP (ESP111).

#ifdef DPC_WIRED_ONLY

#    include "Settings.h"
#    include "Machine/MachineConfig.h"
#    include "Channel.h"
#    include "Error.h"
#    include "Module.h"
#    include "Authentication.h"
#    include "Main.h"
#    include "WebUIServer.h"
#    include "NetSettings.h"
#    include "NetLib.h"

#    include <cstring>
#    include <string>

namespace WebUI {
    std::string ethIp();  // EthConfig.cpp

    std::string myHostname() { return net_hostname(); }
    std::string webServerIp() { return ethIp(); }

    class NetInfo : public Module {
        static Error showIP(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP111
            log_stream(out, parameter << webServerIp());
            return Error::Ok;
        }

        static Error showFwInfoJSON(const char* parameter, Channel& out) {  // ESP800
            if (strstr(parameter, "json=yes") == NULL) {
                return Error::InvalidStatement;
            }
            JSONencoder j(&out);
            j.begin();
            j.member("cmd", "800");
            j.member("status", "ok");
            j.begin_member_object("data");
            j.member("FWVersion", git_info);
            j.member("FWTarget", "FluidNC");
            j.member("FWTargetId", "60");
            j.member("WebUpdate", "Enabled");
            j.member("Setup", "Disabled");
            j.member("SDConnection", "direct");
            j.member("SerialProtocol", "Socket");
#    ifdef ENABLE_AUTHENTICATION
            j.member("Authentication", "Enabled");
#    else
            j.member("Authentication", "Disabled");
#    endif
            j.member("WebCommunication", "Synchronous");
            j.member("WebSocketIP", webServerIp());
            j.member("WebSocketPort", std::to_string(WebUI_Server::port()));
            j.member("HostName", net_hostname());
            j.member("WiFiMode", "None");
            j.member("FlashFileSystem", "LittleFS");
            j.member("HostPath", "/");
            j.member("Time", "none");
            std::string axisLetters;
            for (axis_t axis = X_AXIS; axis < Axes::_numberAxis; axis++) {
                axisLetters += Axes::axisName(axis);
            }
            j.member("Axisletters", axisLetters);
            j.end_object();
            j.end();
            return Error::Ok;
        }

        static Error showFwInfo(const char* parameter, AuthenticationLevel auth_level, Channel& out) {  // ESP800
            if (parameter != NULL && paramIsJSON(parameter)) {
                return showFwInfoJSON(parameter, out);
            }
            LogStream s(out, "FW version: FluidNC ");
            s << git_info;
            s << " # FW target:grbl-embedded  # FW HW:Direct SD  # primary sd:";
            (config->_sdCard->config_ok) ? s << "/sd" : s << "none";
            s << " # secondary sd:none  # authentication:";
#    ifdef ENABLE_AUTHENTICATION
            s << "yes";
#    else
            s << "no";
#    endif
            s << " # webcommunication: Sync: ";
            s << std::to_string(WebUI_Server::port());
            s << " # hostname:";
            s << net_hostname();
            s << " # axis:" << Axes::_numberAxis;
            return Error::Ok;
        }

    public:
        NetInfo(const char* name) : Module(name) {}

        void init() override {
            new WebReportCommand(NULL, WEBCMD, WG, "ESP800", "Firmware/Info", showFwInfo, anyState);
            new WebReportCommand(NULL, WEBCMD, WG, "ESP111", "System/IP", showIP);
        }

        // $I: the same line as before with Ethernet in use
        void build_info(Channel& channel) override { log_msg_to(channel, "No Wifi"); }
    };

    ModuleFactory::InstanceBuilder<NetInfo> __attribute__((init_priority(105))) net_info_module("netinfo", true);
}
#endif
