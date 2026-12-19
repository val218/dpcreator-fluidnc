// See Driver/web_conn_limit.h.
#include "Driver/web_conn_limit.h"

#include <lwip/opt.h>
#include <lwip/tcp.h>
#include <lwip/priv/tcp_priv.h>  // tcp_listen_pcbs
#include <lwip/tcpip.h>
#include <lwip/priv/tcpip_priv.h>  // tcpip_api_call: run inside lwIP's context

namespace {
#if TCP_LISTEN_BACKLOG
    tcp_accept_fn     s_server_accept = nullptr;  // the web server's own (AsyncTCP)
    tcp_pcb_listen*   s_listen        = nullptr;
    uint8_t           s_max           = 0;

    // Runs on the lwIP thread for every new connection. lwIP has released the
    // handshake's backlog slot just before; take it again until this
    // connection closes (lwIP releases it on close, abort or reset).
    err_t limited_accept(void* arg, struct tcp_pcb* pcb, err_t err) {
        if (pcb && err == ERR_OK) tcp_backlog_delayed(pcb);
        return s_server_accept ? s_server_accept(arg, pcb, err) : ERR_VAL;
    }

    struct Call {
        ::tcpip_api_call_data base;  // must be first
        uint16_t                   port;
        uint8_t                    max;
        bool                       ok;
    };
    err_t install(::tcpip_api_call_data* d) {
        Call* c = reinterpret_cast<Call*>(d);
        c->ok   = false;
        for (struct tcp_pcb_listen* l = tcp_listen_pcbs.listen_pcbs; l; l = l->next) {
            if (l->local_port != c->port) continue;
            if (l->accept != limited_accept) {
                s_server_accept = l->accept;
                l->accept       = limited_accept;
            }
            l->backlog = c->max;
            s_listen   = l;
            s_max      = c->max;
            c->ok      = true;
            break;
        }
        return ERR_OK;
    }
#endif
}

bool web_conn_limit(uint16_t port, uint8_t max_conns) {
#if TCP_LISTEN_BACKLOG
    Call c {};
    c.port = port;
    c.max  = max_conns;
    tcpip_api_call(install, &c.base);
    return c.ok;
#else
    (void)port;
    (void)max_conns;
    return false;
#endif
}

void web_conn_limit_off() {
#if TCP_LISTEN_BACKLOG
    s_listen = nullptr;  // the server is going away with its listening socket
    s_max    = 0;
#endif
}

std::string web_conn_report() {
#if TCP_LISTEN_BACKLOG
    if (!s_listen || !s_max) return "";
    // A plain read of a byte lwIP updates: good enough for a report.
    return "web connections: " + std::to_string(s_listen->accepts_pending) + " of " + std::to_string(s_max);
#else
    return "";
#endif
}
