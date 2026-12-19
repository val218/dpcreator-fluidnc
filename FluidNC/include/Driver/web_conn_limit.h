// Driver/web_conn_limit.h - at most N web connections at once (R3.1).
//
// Three WebUIs loading after a restart opened ~18 connections at once and took
// internal RAM from ~20 KB to 6 KB. This caps how many connections to the web
// port are open at the same time, below the web server, in lwIP itself: every
// accepted connection holds a slot of the listening socket's backlog until it
// is closed (tcp_backlog_delayed); a browser's further connection attempts are
// not answered while all slots are taken, and it tries again by itself (TCP
// SYN retry, ~1 s). Nothing is refused, a page only loads a little later.
#pragma once
#include <cstdint>
#include <string>

// After the web server listens on `port`: limit it to `max_conns` at once.
// false: no listening socket on that port, or lwIP without the backlog option.
bool web_conn_limit(uint16_t port, uint8_t max_conns);
void web_conn_limit_off();  // before the web server is deleted
// "web connections: n of max" for $Heap/Show ("" when not limited).
std::string web_conn_report();
