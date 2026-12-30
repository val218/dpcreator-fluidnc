// Copyright (c) 2026 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "NetSettings.h"
#include "Module.h"
#include "Config.h"
#include "Machine/MachineConfig.h"

#include "NetLib.h"
#if MAX_N_ETH
#    include <ETH.h>
#endif

#include <cctype>

namespace WebUI {
    EnumSetting*     _network_type = nullptr;
    HostnameSetting* _hostname     = nullptr;

    static constexpr int MAX_HOSTNAME_LENGTH = 32;
    static constexpr int MIN_HOSTNAME_LENGTH = 1;

    static const enum_opt_t networkTypeOptions = {
#ifndef DPC_WIRED_ONLY
        { "WiFi", NetworkTypeWiFi },
#endif
        { "Ethernet", NetworkTypeEthernet },
    };

#ifdef DPC_WIRED_ONLY
    // R3 / R3.1: Ethernet only. Without an ethernet: section the machine
    // config adds one with the board's own pins (MachineConfig::afterParse).
    bool        ethernetFallbackToWiFi() { return false; }
    NetworkType networkType() { return NetworkTypeEthernet; }
    bool        networkEnabled() { return config->_ethernet != nullptr; }
    bool        networkConnected() { return config->_ethernet && config->_ethernet->config_ok && ETH.hasIP(); }

    // $Network/Type stays, so that whoever reads it gets an answer; there is
    // only one value.
    class NetworkTypeSetting : public EnumSetting {
    public:
        NetworkTypeSetting() : EnumSetting("Network type", WEBSET, WA, NULL, "network/type", NetworkTypeEthernet, &networkTypeOptions) {
            if (get() != NetworkTypeEthernet) {
                log_warn("This controller has no Wi-Fi any more: it uses the network cable (saved setting was $Network/Type=WiFi)");
                setDefault();
            }
        }
        Error setStringValue(std::string_view s) override {
            Error err = EnumSetting::setStringValue(s);
            if (err == Error::BadNumberFormat) {
                log_no_wifi();
            }
            return err;
        }
    };

    void log_no_wifi() { log_error("This controller has no Wi-Fi: connect it with a network cable"); }

    // Names that only exist in firmware with Wi-Fi. A script that still sends
    // one gets the reason with its error (ProcessSettings.cpp).
    bool is_wifi_command(std::string_view name) {
        for (const char* p : { "wifi/", "sta/", "ap/" }) {
            if (string_util::starts_with_ignore_case(name, p)) {
                return true;
            }
        }
        for (const char* p : { "ESP100", "ESP101", "ESP102", "ESP103", "ESP105", "ESP106", "ESP107", "ESP108", "ESP116", "ESP410" }) {
            if (string_util::equal_ignore_case(name, p)) {
                return true;
            }
        }
        return false;
    }

    // An earlier firmware may have saved the name and password of the owner's
    // Wi-Fi. Nothing reads them now, so they do not stay in the chip.
    static void forget_wifi() {
        bool found = false;
        for (const char* key : { "Sta/SSID", "Sta/Password", "AP/SSID", "AP/Password" }) {
            size_t len = 0;
            if (!nvs.get_str(key, nullptr, &len)) {
                nvs.erase_key(key);
                found = true;
            }
        }
        if (found) {
            log_info("Saved Wi-Fi names and passwords erased: this controller has no Wi-Fi");
        }
    }
#else
    // $network/type=Ethernet with no ethernet: section in config.yaml (e.g. a
    // fresh flash with the default config) would leave the board with no
    // network at all - only USB. Use WiFi instead (saved network, else the
    // FluidNC access point) until the config has an ethernet: section again;
    // the stored setting is untouched.
    bool ethernetFallbackToWiFi() {
#if MAX_N_ETH
        return _network_type && NetworkType(_network_type->get()) == NetworkTypeEthernet && config && !config->_ethernet;
#else
        return false;
#endif
    }

    NetworkType networkType() {
        if (ethernetFallbackToWiFi()) {
            return NetworkTypeWiFi;
        }
        return _network_type ? NetworkType(_network_type->get()) : NetworkTypeWiFi;
    }

    bool networkEnabled() {
        switch (networkType()) {
            case NetworkTypeEthernet:
#if MAX_N_ETH
                return config->_ethernet != nullptr;
#else
                return false;
#endif
            case NetworkTypeWiFi:
            default:
                return WiFi.getMode() != WIFI_OFF;
        }
    }

    bool networkConnected() {
        switch (networkType()) {
            case NetworkTypeEthernet:
#if MAX_N_ETH
                return config->_ethernet && config->_ethernet->config_ok && ETH.hasIP();
#else
                return false;
#endif
            case NetworkTypeWiFi:
            default:
                return WiFi.status() == WL_CONNECTED;
        }
    }

#endif  // DPC_WIRED_ONLY

    HostnameSetting::HostnameSetting(const char* description, const char* grblName, const char* name, const char* defVal) :
        StringSetting(description, WEBSET, WA, grblName, name, defVal, MIN_HOSTNAME_LENGTH, MAX_HOSTNAME_LENGTH) {
        load();
    }
    Error HostnameSetting::setStringValue(std::string_view s) {
        // Hostname strings may contain only letters, digits and -
        for (auto const& c : s) {
            if (c == ' ' || !(isdigit(c) || isalpha(c) || c == '-')) {
                return Error::InvalidValue;
            }
        }
        return StringSetting::setStringValue(s);
    }

    class NetSettingsModule : public Module {
    public:
        NetSettingsModule(const char* name) : Module(name) {}
        void init() override {
            // dpCREATOR R3.1: the controller is dpc.local. Units still on the old
            // default ("fluidnc") move to it once; a name the owner chose stays.
            _hostname     = new HostnameSetting("Hostname", "ESP112", "Hostname", "dpc");
            if (strcmp(_hostname->get(), "fluidnc") == 0) {
                _hostname->setStringValue("dpc");
                log_info("Hostname: fluidnc -> dpc (the controller is now http://dpc.local)");
            }
#ifdef DPC_WIRED_ONLY
            _network_type = new NetworkTypeSetting();
            forget_wifi();
#else
#    if MAX_N_ETH
            // dpCREATOR boards ship with a W5500: Ethernet (DHCP by default) out of
            // the box. Without an ethernet: section networkType() falls back to WiFi.
            constexpr int defaultNetworkType = NetworkTypeEthernet;
#    else
            constexpr int defaultNetworkType = NetworkTypeWiFi;
#    endif
            _network_type = new EnumSetting("Network type", WEBSET, WA, NULL, "network/type", defaultNetworkType, &networkTypeOptions);
#endif
        }
    };

    // init_priority must be lower than WiFi/Ethernet (105) so _hostname and
    // _network_type exist by the time those modules init().
    ModuleFactory::InstanceBuilder<NetSettingsModule> __attribute__((init_priority(104))) net_settings_module("netsettings", true);
}
