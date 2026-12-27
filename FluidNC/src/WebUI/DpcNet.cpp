// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Finding the R3 on any network without network knowledge (docs: DPC-UP,
// 02-r3-firmware A2/A3/A5):
//
//  - Link-local fallback (RFC 3927): Ethernet in DHCP mode with the cable in
//    but no lease after 15 s -> 169.254.x.y from the chip ID (ARP-probed, the
//    next one on a conflict). A laptop on a direct cable does the same, so
//    http://<hostname>.local and the address on the pendant work without a
//    router. Meanwhile a DHCP DISCOVER goes out every 30 s; the first OFFER
//    switches back to DHCP. Cable out: DHCP again from scratch at the next plug.
//    No DHCP server here (it could break a customer's LAN).
//  - UDP discovery on port 47800: "DPC?" -> one JSON line to the sender
//    (unicast; broadcasts answered too, at most 5 replies a second).
//  - mDNS: _dpcreator._tcp with TXT id=, fw=, name= (the http service and the
//    host name are Mdns.cpp's / the web server's).
//  - The pendant's Network screen: [DPC:NET mode=dhcp|static|linklocal|none
//    ip=.. mask=.. host=.. link=up|down] to the pendant on every change and
//    when it connects.
//  - $DPC/Net/Mode=dhcp|static, $DPC/Net/Static=ip,mask,gw, $DPC/Net/Reset
//    (DHCP + link-local; passwords and everything else stay), $DPC/Net/Show.
#include "../TimeStamp.h"
#include "Config.h"

// Ethernet builds with the WebUI (the R3): this folder is compiled only with
// the WebUI, and MAX_N_ETH is 0 off the ESP32-S3.
#if MAX_N_ETH

#include "Channel.h"
#include "Job.h"
#include "Logging.h"
#include "Machine/MachineConfig.h"
#include "Module.h"
#include "PendantLink.h"
#include "Report.h"  // git_info
#include "Settings.h"
#include "System.h"  // state_name
#include "UartChannel.h"
#include "WebUI/NetSettings.h"
#include "WebUI/WebUIServer.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <lwip/etharp.h>
#include <lwip/netif.h>
#include <lwip/sockets.h>
#include <lwip/tcpip.h>
#include <mdns.h>

#include <cstring>
#include <string>

#include <ETH.h>

extern bool fluidnc_ethernet_active() __attribute__((weak));
extern "C" void* esp_netif_get_netif_impl(esp_netif_t* esp_netif);  // esp_netif_net_stack.h (two headers of that name)

namespace WebUI {
    extern EnumSetting*   dpc_eth_ip_mode();  // EthConfig.cpp
    extern IPaddrSetting* dpc_eth_ip();
    extern IPaddrSetting* dpc_eth_gateway();
    extern IPaddrSetting* dpc_eth_netmask();
}

namespace DpcNet {
    constexpr uint16_t DISCOVERY_PORT = 47800;
    constexpr uint32_t LEASE_WAIT_MS  = 15000;  // link up, no lease: link-local after this
    constexpr uint32_t PROBE_EVERY_MS = 30000;  // link-local: a DHCP DISCOVER this often
    constexpr uint32_t PROBE_WAIT_MS  = 2000;   // ... and how long to listen for an OFFER

    static std::string chip_id() {
        uint8_t m[6] = {};
        esp_efuse_mac_get_default(m);
        char b[13];
        snprintf(b, sizeof(b), "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        return b;
    }

    static std::string ip_str(uint32_t a) {  // network byte order
        char b[16];
        snprintf(b, sizeof(b), "%u.%u.%u.%u", unsigned(a & 0xff), unsigned((a >> 8) & 0xff), unsigned((a >> 16) & 0xff), unsigned(a >> 24));
        return b;
    }

    static bool parse_ip(const std::string& s, uint32_t& out) {
        unsigned a, b, c, d;
        char     x;
        if (sscanf(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &x) != 4 || a > 255 || b > 255 || c > 255 || d > 255) {
            return false;
        }
        out = a | (b << 8) | (c << 16) | (d << 24);
        return true;
    }

    // ---- the Ethernet interface
    static esp_netif_t* eth_netif() { return esp_netif_get_handle_from_ifkey("ETH_DEF"); }

    static bool eth_on() { return fluidnc_ethernet_active && fluidnc_ethernet_active(); }

    static bool link_up() {
#if MAX_N_ETH
        return eth_on() && ETH.linkUp();
#else
        return false;
#endif
    }

    static bool dhcp_mode() { return WebUI::dpc_eth_ip_mode() && WebUI::dpc_eth_ip_mode()->get() == 0; }

    struct Addr {
        uint32_t ip = 0, mask = 0, gw = 0;
    };

    static Addr current() {
        Addr a;
        if (eth_on()) {
            esp_netif_ip_info_t i;
            if (eth_netif() && esp_netif_get_ip_info(eth_netif(), &i) == ESP_OK) {
                a.ip = i.ip.addr, a.mask = i.netmask.addr, a.gw = i.gw.addr;
            }
        } else if (WiFi.getMode() == WIFI_STA || WiFi.getMode() == WIFI_AP_STA) {
            a.ip = (uint32_t)WiFi.localIP(), a.mask = (uint32_t)WiFi.subnetMask(), a.gw = (uint32_t)WiFi.gatewayIP();
        } else if (WiFi.getMode() == WIFI_AP) {
            a.ip = (uint32_t)WiFi.softAPIP(), a.mask = 0x00ffffff;
        }
        return a;
    }

    static bool is_link_local(uint32_t ip) { return (ip & 0xffff) == (169 | (254 << 8)); }

    // ---- link-local state
    enum class LL : uint8_t { Off, Probing, On };
    static LL       _ll       = LL::Off;
    static uint32_t _linkAt   = 0;  // link came up (0 = down / not watching)
    static uint32_t _probeAt  = 0;  // ARP probe sent / last DHCP DISCOVER
    static uint32_t _cand     = 0;  // the link-local address being probed (network order)
    static int      _tries    = 0;
    static int      _dsock    = -1;  // DHCP DISCOVER socket while listening for an OFFER
    static uint32_t _xid      = 0;
    static uint32_t _dsentAt  = 0;

    static uint32_t candidate(int n) {
        uint8_t m[6] = {};
        esp_efuse_mac_get_default(m);
        uint32_t v  = ((uint32_t(m[3]) << 16) | (uint32_t(m[4]) << 8) | m[5]) + uint32_t(n) * 7919;
        uint8_t  x  = uint8_t(1 + (v >> 8) % 254);  // 169.254.1.0 - 169.254.254.255
        uint8_t  y  = uint8_t(v & 0xff);
        return 169u | (254u << 8) | (uint32_t(x) << 16) | (uint32_t(y) << 24);
    }

    struct ArpQ {
        netif*   nif;
        uint32_t ip;
        bool     seen;
    };
    // In lwIP's core: send an ARP probe (sender address 0.0.0.0 while the
    // interface has none), or look the address up in the ARP table.
    static void arp_probe(netif* nif, uint32_t ip) {
        ip4_addr_t a;
        a.addr = ip;
        LOCK_TCPIP_CORE();
        etharp_request(nif, &a);
        UNLOCK_TCPIP_CORE();
    }
    static bool arp_seen(netif* nif, uint32_t ip) {
        ip4_addr_t        a;
        struct eth_addr*  mac = nullptr;
        const ip4_addr_t* got = nullptr;
        a.addr                = ip;
        LOCK_TCPIP_CORE();
        bool seen = etharp_find_addr(nif, &a, &mac, &got) >= 0;
        UNLOCK_TCPIP_CORE();
        return seen;
    }

    static netif* lwip_netif() {
        esp_netif_t* e = eth_netif();
        return e ? (netif*)esp_netif_get_netif_impl(e) : nullptr;
    }

    static void notify();

    static void dhcp_probe_close() {
        if (_dsock >= 0) {
            lwip_close(_dsock);
            _dsock = -1;
        }
    }

    static void ll_stop(bool restartDhcp) {
        dhcp_probe_close();
        if (_ll != LL::Off && restartDhcp && eth_netif()) {
            esp_netif_dhcpc_start(eth_netif());  // back to DHCP (keeps the address until a lease)
        }
        _ll = LL::Off;
    }

    static void ll_begin() {
        esp_netif_t* e = eth_netif();
        if (!e) {
            return;
        }
        esp_netif_dhcpc_stop(e);  // the DHCP client gave nothing in 15 s; DISCOVERs go on (dhcp_probe)
        _ll    = LL::Probing;
        _tries = 0;
        _cand  = candidate(0);
        if (netif* n = lwip_netif()) {
            arp_probe(n, _cand);
        }
        _probeAt = millis();
        log_info("Network: no DHCP lease in 15 s, trying link-local " << ip_str(_cand));
    }

    static void ll_assign() {
        esp_netif_t*        e = eth_netif();
        esp_netif_ip_info_t i = {};
        i.ip.addr             = _cand;
        i.netmask.addr        = 0x0000ffff;  // 255.255.0.0
        i.gw.addr             = 0;
        if (!e || esp_netif_set_ip_info(e, &i) != ESP_OK) {
            log_warn("Network: cannot set the link-local address");
            ll_stop(true);
            return;
        }
        _ll      = LL::On;
        _probeAt = millis() - PROBE_EVERY_MS + 5000;  // first DHCP check 5 s from now
        mdns_netif_action(e, mdns_event_actions_t(MDNS_EVENT_ENABLE_IP4 | MDNS_EVENT_ANNOUNCE_IP4));
        log_info("Network: link-local address " << ip_str(_cand) << " (no DHCP server; direct cable?)");
        notify();
    }

    // A DHCP DISCOVER from the link-local address; any OFFER means a DHCP
    // server is there now: back to DHCP.
    static void dhcp_probe_send() {
        dhcp_probe_close();
        int s = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s < 0) {
            return;
        }
        int on = 1;
        lwip_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        lwip_setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
        sockaddr_in me = {};
        me.sin_family  = AF_INET;
        me.sin_port    = htons(68);
        if (lwip_bind(s, (sockaddr*)&me, sizeof(me)) < 0) {
            lwip_close(s);
            return;
        }
        lwip_fcntl(s, F_SETFL, O_NONBLOCK);
        uint8_t p[300] = {};
        p[0] = 1, p[1] = 1, p[2] = 6;  // BOOTREQUEST, Ethernet, 6-byte MAC
        _xid = esp_random();
        memcpy(p + 4, &_xid, 4);
        p[10] = 0x80;  // broadcast reply
        esp_efuse_mac_get_default(p + 28);  // chaddr: the Ethernet MAC is derived; the base MAC is fine to ask with
        if (eth_netif()) {
            esp_netif_get_mac(eth_netif(), p + 28);
        }
        p[236] = 99, p[237] = 130, p[238] = 83, p[239] = 99;  // magic cookie
        int k  = 240;
        p[k++] = 53, p[k++] = 1, p[k++] = 1;           // DISCOVER
        p[k++] = 55, p[k++] = 2, p[k++] = 1, p[k++] = 3;  // ask for mask, router
        p[k++] = 255;
        sockaddr_in to     = {};
        to.sin_family      = AF_INET;
        to.sin_port        = htons(67);
        to.sin_addr.s_addr = 0xffffffff;
        lwip_sendto(s, p, sizeof(p), 0, (sockaddr*)&to, sizeof(to));
        _dsock   = s;
        _dsentAt = millis();
    }

    static bool dhcp_probe_offer() {
        if (_dsock < 0) {
            return false;
        }
        uint8_t p[600];
        int     n;
        while ((n = lwip_recv(_dsock, p, sizeof(p), 0)) > 0) {
            if (n < 243 || p[0] != 2 || memcmp(p + 4, &_xid, 4) != 0 || p[236] != 99 || p[239] != 99) {
                continue;
            }
            for (int k = 240; k + 2 < n && p[k] != 255;) {
                if (p[k] == 0) {
                    ++k;
                    continue;
                }
                if (p[k] == 53 && p[k + 1] == 1 && p[k + 2] == 2) {
                    return true;  // an OFFER
                }
                k += 2 + p[k + 1];
            }
        }
        if (millis() - _dsentAt > PROBE_WAIT_MS) {
            dhcp_probe_close();
        }
        return false;
    }

    static void ll_poll() {
        if (!eth_on() || !dhcp_mode()) {
            if (_ll != LL::Off) {
                ll_stop(false);
            }
            _linkAt = 0;
            return;
        }
        uint32_t now = millis();
        if (!link_up()) {
            if (_ll != LL::Off) {
                ll_stop(true);  // the next cable: DHCP from the start
                log_info("Network: cable out");
            }
            _linkAt = 0;
            return;
        }
        if (!_linkAt) {
            _linkAt = now ? now : 1;
        }
        Addr a = current();
        switch (_ll) {
            case LL::Off:
                if (!a.ip && now - _linkAt >= LEASE_WAIT_MS) {
                    ll_begin();
                }
                break;
            case LL::Probing:
                if (now - _probeAt < 1000) {
                    break;
                }
                if (netif* n = lwip_netif(); n && arp_seen(n, _cand)) {
                    log_info("Network: " << ip_str(_cand) << " is taken");
                    if (++_tries >= 10) {
                        log_warn("Network: no free link-local address");
                        ll_stop(true);
                        _linkAt = now;  // try again after another 15 s
                        break;
                    }
                    _cand = candidate(_tries);
                    arp_probe(n, _cand);
                    _probeAt = now;
                    break;
                }
                ll_assign();
                break;
            case LL::On:
                if (dhcp_probe_offer()) {
                    log_info("Network: a DHCP server answered, back to DHCP");
                    ll_stop(true);
                    _linkAt = now;
                    notify();
                    break;
                }
                if (_dsock < 0 && now - _probeAt >= PROBE_EVERY_MS) {
                    _probeAt = now;
                    dhcp_probe_send();
                }
                break;
        }
    }

    // ---- what the pendant and the finder are told
    static const char* mode_name() {
        if (eth_on()) {
            Addr a = current();
            if (!link_up() || !a.ip) {
                return "none";
            }
            if (is_link_local(a.ip)) {
                return "linklocal";
            }
            return dhcp_mode() ? "dhcp" : "static";
        }
        Addr a = current();
        return a.ip ? "wifi" : "none";
    }

    static std::string host() {
        const char* h = WiFi.getHostname();  // Network.setHostname() for Ethernet too (EthConfig)
        return std::string(h && *h ? h : "dpc") + ".local";  // the default hostname (NetSettings.cpp)
    }

    static std::string fw_version() {
        std::string v = git_info;
        size_t      sp = v.find(' ');
        return sp == std::string::npos ? v : v.substr(0, sp);
    }

    static std::string net_line() {
        Addr a = current();
        return std::string("[DPC:NET mode=") + mode_name() + " ip=" + ip_str(a.ip) + " mask=" + ip_str(a.mask) + " gw=" + ip_str(a.gw) +
               " host=" + host() + " link=" + (eth_on() ? (link_up() ? "up" : "down") : (a.ip ? "up" : "down")) + "]";
    }

    static std::string _lastLine;
    static bool        _pendantWasConnected = false;

    static void notify() { _lastLine.clear(); }  // sent at the next poll

    static void pendant_poll_net() {
        UartChannel* ch = pendant_channel();
        if (!ch) {
            return;
        }
        bool        connected = strcmp(pendant_state_name(), "connected") == 0;
        std::string line      = net_line();
        if ((connected && !_pendantWasConnected) || (connected && line != _lastLine)) {
            ch->sendLine(MsgLevelNone, line);
            _lastLine = line;
        }
        _pendantWasConnected = connected;
    }

    // ---- UDP discovery
    static int      _usock   = -1;
    static uint32_t _winAt   = 0;
    static int      _winSent = 0;

    static void discovery_open() {
        int s = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s < 0) {
            return;
        }
        int on = 1;
        lwip_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        lwip_setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
        sockaddr_in me = {};
        me.sin_family  = AF_INET;
        me.sin_port    = htons(DISCOVERY_PORT);
        if (lwip_bind(s, (sockaddr*)&me, sizeof(me)) < 0) {
            lwip_close(s);
            return;
        }
        lwip_fcntl(s, F_SETFL, O_NONBLOCK);
        _usock = s;
    }

    static std::string json_str(const std::string& s) {
        std::string o = "\"";
        for (char c : s) {
            if (c == '"' || c == '\\') {
                o += '\\';
            }
            if ((unsigned char)c >= 0x20) {
                o += c;
            }
        }
        return o + "\"";
    }

    static std::string discovery_reply() {
        Addr a = current();
        return std::string("{\"dpc\":1,\"type\":1,\"id\":") + json_str(chip_id()) + ",\"name\":" + json_str(config ? config->_name : "") +
               ",\"hw\":" + json_str(config ? config->_board : "") + ",\"fw\":" + json_str(fw_version()) + ",\"ip\":" + json_str(ip_str(a.ip)) +
               ",\"mask\":" + json_str(ip_str(a.mask)) + ",\"mode\":" + json_str(mode_name()) + ",\"host\":" + json_str(host()) +
               ",\"port\":" + std::to_string(WebUI::WebUI_Server::port()) + ",\"state\":" + json_str(state_name()) + "}";
    }

    static void discovery_poll() {
        if (_usock < 0) {
            if (current().ip) {
                discovery_open();
            }
            return;
        }
        uint8_t     buf[64];
        sockaddr_in from;
        socklen_t   fl;
        int         n;
        while (fl = sizeof(from), (n = lwip_recvfrom(_usock, buf, sizeof(buf), 0, (sockaddr*)&from, &fl)) > 0) {
            if (n < 4 || memcmp(buf, "DPC?", 4) != 0) {
                continue;
            }
            uint32_t now = millis();
            if (now - _winAt >= 1000) {
                _winAt = now, _winSent = 0;
            }
            if (++_winSent > 5) {
                continue;  // at most 5 replies a second
            }
            std::string r = discovery_reply();
            lwip_sendto(_usock, r.data(), r.size(), 0, (sockaddr*)&from, fl);
        }
    }

    // ---- mDNS service record
    static bool     _mdnsDone = false;
    static uint32_t _mdnsTry  = 0;
    static void     mdns_poll() {
        if (_mdnsDone || !current().ip || (_mdnsTry && millis() - _mdnsTry < 5000)) {
            return;
        }
        _mdnsTry            = stamp_ms(millis());
        std::string     id  = chip_id();
        std::string     fw  = fw_version();
        std::string     nm  = config ? config->_name : "";
        mdns_txt_item_t t[] = { { "id", id.c_str() }, { "fw", fw.c_str() }, { "name", nm.c_str() } };
        // Only while mDNS runs (Mdns.cpp, $MDNS/Enable): tried every 5 s until it is
        if (mdns_service_exists("_dpcreator", "_tcp", NULL) ||
            mdns_service_add(NULL, "_dpcreator", "_tcp", WebUI::WebUI_Server::port(), t, 3) == ESP_OK) {
            _mdnsDone = true;
        }
    }

    // ---- commands
    static Error apply_dhcp() {
#if MAX_N_ETH
        if (eth_on()) {
            ll_stop(false);
            ETH.config(IPAddress((uint32_t)0), IPAddress((uint32_t)0), IPAddress((uint32_t)0));  // back to DHCP
            if (eth_netif()) {
                esp_netif_dhcpc_start(eth_netif());
            }
            _linkAt = millis();
        }
#endif
        notify();
        return Error::Ok;
    }

    static Error apply_static() {
#if MAX_N_ETH
        if (eth_on()) {
            ll_stop(false);
            uint32_t ip = (uint32_t)WebUI::dpc_eth_ip()->get(), gw = (uint32_t)WebUI::dpc_eth_gateway()->get(),
                     mk = (uint32_t)WebUI::dpc_eth_netmask()->get();
            if (!ETH.config(IPAddress(ip), IPAddress(gw), IPAddress(mk), IPAddress(gw))) {
                return Error::InvalidValue;
            }
        }
#endif
        notify();
        return Error::Ok;
    }

    static bool busy(Channel& out) {
        if (Job::active() || !(state_is(State::Idle) || state_is(State::Alarm))) {
            log_error_to(out, "Network: only when Idle (no job)");
            return true;
        }
        return false;
    }

    static Error cmd_show(const char*, AuthenticationLevel, Channel& out) {
        std::string l = net_line();
        l.pop_back();  // log_stream closes the bracket
        log_stream(out, l);
        return Error::Ok;
    }

    static Error cmd_mode(const char* value, AuthenticationLevel, Channel& out) {
        if (!value || !WebUI::dpc_eth_ip_mode()) {
            return Error::InvalidValue;
        }
        if (busy(out)) {
            return Error::IdleError;
        }
        std::string v = value;
        if (v == "dhcp") {
            WebUI::dpc_eth_ip_mode()->setDefault();  // DHCP
            return apply_dhcp();
        }
        if (v == "static") {
            if (!(uint32_t)WebUI::dpc_eth_ip()->get()) {
                log_error_to(out, "Network: set the address first ($DPC/Net/Static=ip,mask,gw)");
                return Error::InvalidValue;
            }
            WebUI::dpc_eth_ip_mode()->setStringValue("Static");
            return apply_static();
        }
        return Error::InvalidValue;
    }

    static Error cmd_static(const char* value, AuthenticationLevel, Channel& out) {
        if (!value || !WebUI::dpc_eth_ip_mode()) {
            return Error::InvalidValue;
        }
        if (busy(out)) {
            return Error::IdleError;
        }
        std::string v = value, p[3];
        for (int i = 0, k = 0; i < 3; ++i) {
            size_t c = v.find(',', k);
            p[i]     = v.substr(k, c == std::string::npos ? std::string::npos : c - k);
            k        = c == std::string::npos ? v.size() : c + 1;
        }
        uint32_t ip, mk, gw;
        if (!parse_ip(p[0], ip) || !parse_ip(p[1], mk) || !parse_ip(p[2], gw) || !ip || !mk) {
            log_error_to(out, "Network: $DPC/Net/Static=ip,mask,gateway");
            return Error::InvalidValue;
        }
        if (WebUI::dpc_eth_ip()->setStringValue(p[0]) != Error::Ok || WebUI::dpc_eth_netmask()->setStringValue(p[1]) != Error::Ok ||
            WebUI::dpc_eth_gateway()->setStringValue(p[2]) != Error::Ok) {
            return Error::InvalidValue;
        }
        WebUI::dpc_eth_ip_mode()->setStringValue("Static");
        return apply_static();
    }

    static Error cmd_reset(const char*, AuthenticationLevel, Channel& out) {
        if (!WebUI::dpc_eth_ip_mode()) {
            return Error::InvalidValue;
        }
        if (busy(out)) {
            return Error::IdleError;
        }
        WebUI::dpc_eth_ip_mode()->setDefault();
        WebUI::dpc_eth_ip()->setDefault();
        WebUI::dpc_eth_gateway()->setDefault();
        WebUI::dpc_eth_netmask()->setDefault();
        log_info("Network: reset to DHCP (link-local without a DHCP server)");
        return apply_dhcp();
    }

    class Module_ : public Module {
    public:
        Module_(const char* name) : Module(name) {}
        void init() override {
            new UserCommand("DNS", "DPC/Net/Show", cmd_show, anyState);
            new UserCommand("DNM", "DPC/Net/Mode", cmd_mode, anyState);
            new UserCommand("DNST", "DPC/Net/Static", cmd_static, anyState);
            new UserCommand("DNR", "DPC/Net/Reset", cmd_reset, anyState);
        }
        void poll() override {
            static uint32_t last = 0;
            uint32_t        now  = millis();
            if (now - last < 100) {
                return;
            }
            last = now;
            ll_poll();
            discovery_poll();
            mdns_poll();
            pendant_poll_net();
        }
    };

    ModuleFactory::InstanceBuilder<Module_> __attribute__((init_priority(108))) dpcnet_module("dpcnet", true);
}

#endif  // MAX_N_ETH
