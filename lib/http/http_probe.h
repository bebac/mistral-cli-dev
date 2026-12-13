#ifndef MISTRAL_HTTP_PROBE_H
#define MISTRAL_HTTP_PROBE_H

#include "http/tcp_connect_task.h"

#include <chrono>
#include <string>

namespace mistral::net
{
  // One-shot HTTP(S) reachability probe.
  //
  // Resolves the host on the blocking pool (getaddrinfo must not run on
  // the scheduler thread), connects with the non-blocking tcp_connect
  // base, performs the TLS handshake for https endpoints, then sends a
  // plain GET through http::client_context and reports whether the
  // server answered with a 2xx status.
  //
  // This replaces the hand-rolled HTTP/1.1 socket code that used to live
  // in mcp_manager::http_check: it speaks real HTTP (status parsing,
  // headers, Connection: close) and works for both http and https.
  //
  // The probe is a capability object, not a spawned task: callers create
  // one and co_await probe(). Its own task control block bounds the DNS
  // lookup, so a slow resolver cannot cancel the caller's task.
  class http_probe : public tcp_connect_task
  {
  public:
    // Returns true when the endpoint answered 2xx within the timeout.
    // Any transport failure (DNS, connect, TLS, HTTP error status,
    // timeout) returns false. The connect phase is bounded by the
    // kernel's SYN-retry timeout, as in mcp_client; the HTTP exchange
    // is bounded by `timeout`.
    dripcore::awaitable<bool> probe(const std::string& url, std::chrono::milliseconds timeout);
  };
} // namespace mistral::net

#endif // MISTRAL_HTTP_PROBE_H
