#include "http/http_probe.h"

#include "http/tls_connection.h"

#include <http/client_context.h>
#include <uri.h>

#include <cerrno>
#include <chrono>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>

#include <openssl/ssl.h>

namespace mistral::net
{
  namespace
  {
    struct probe_url
    {
      bool tls = false;
      std::string host;
      uint16_t port = 80;
      std::string path = "/";
      std::string host_header;
    };

    std::optional<probe_url> parse_probe_url(const std::string& url)
    {
      auto parsed = uri::parse(url);
      if (auto* err = std::get_if<uri::parse_error>(&parsed))
      {
        (void)err;
        return std::nullopt;
      }
      auto& u = std::get<uri::uri_view>(parsed);
      if (u.scheme() != "http" && u.scheme() != "https")
        return std::nullopt;

      probe_url parts;
      parts.tls = (u.scheme() == "https");
      parts.host = std::string(u.host());
      if (parts.host.empty())
        return std::nullopt;

      uint16_t default_port = parts.tls ? 443 : 80;
      parts.port = u.port().empty() ? default_port : static_cast<uint16_t>(std::stoi(std::string(u.port())));
      parts.path = u.path().empty() ? "/" : std::string(u.path());
      parts.host_header = (parts.port == default_port) ? parts.host : parts.host + ":" + std::to_string(parts.port);
      return parts;
    }
  } // namespace

  dripcore::awaitable<bool> http_probe::probe(const std::string& url, std::chrono::milliseconds timeout)
  {
    auto parts = parse_probe_url(url);
    if (!parts)
      co_return false;

    auto deadline = std::chrono::steady_clock::now() + timeout;

    // DNS on the blocking pool, bounded by this probe's own control
    // block. A timeout marks only the probe cancelled (it is discarded
    // after probe() returns), never the caller's task.
    std::optional<address_info> addr;
    try
    {
      addr = co_await run_blocking(
        [host = parts->host, port = std::to_string(parts->port)] {
          return address_info::resolve(host, port);
        },
        timeout);
    }
    catch (const dripcore::cancelled&)
    {
      co_return false;
    }
    if (!addr)
      co_return false;

    std::optional<dripcore::socket> sock;
    try
    {
      sock = co_await tcp_connect(*addr);
    }
    catch (const dripcore::cancelled&)
    {
      co_return false;
    }
    catch (const std::exception&)
    {
      co_return false;
    }
    if (!sock)
      co_return false;

    // TLS for https endpoints. No ALPN is offered: the server defaults
    // to HTTP/1.1, which is what client_context speaks here.
    std::unique_ptr<ssl_context> ssl_ctx;
    std::unique_ptr<ssl_handle> ssl;
    if (parts->tls)
    {
      try
      {
        ssl_ctx = std::make_unique<ssl_context>(true);
        ssl = std::make_unique<ssl_handle>(ssl_ctx->get());
        ssl->set_hostname(parts->host, true);
        ssl->set_fd(sock->platform_handle());
        co_await tls_handshake(ssl->get(), sock->platform_handle());
      }
      catch (const dripcore::cancelled&)
      {
        co_return false;
      }
      catch (const std::exception&)
      {
        co_return false;
      }
    }

    auto send_bytes = [&](const void* buf, size_t len) -> ssize_t
    {
      if (ssl)
      {
        errno = 0;
        int n = SSL_write(ssl->get(), buf, static_cast<int>(len));
        if (n <= 0)
          ssl_handle::map_error_to_errno(SSL_get_error(ssl->get(), n));
        return n;
      }
      return sock->send(buf, len, 0);
    };
    auto recv_bytes = [&](void* buf, size_t len) -> ssize_t
    {
      if (ssl)
      {
        errno = 0;
        int n = SSL_read(ssl->get(), buf, static_cast<int>(len));
        if (n <= 0)
          ssl_handle::map_error_to_errno(SSL_get_error(ssl->get(), n));
        return n;
      }
      return sock->recv(buf, len, 0);
    };

    http::client_context ctx;
    ctx.set_protocol_version(http::protocol_version::v1_1);

    http::headers h;
    h.add("Connection", "close");
    h.add("Accept", "*/*");
    auto stream = ctx.open_stream();
    stream.send_headers("GET", parts->path, parts->host_header, h, true);

    int status = 0;
    bool complete = false;
    bool closed = false;

    while (true)
    {
      while (ctx.has_events())
      {
        auto evt = ctx.next_event();
        if (!evt)
          break;
        switch (evt->type)
        {
        case http::event_type::headers:
        {
          const auto& hdrs = std::get<http::headers>(evt->payload);
          auto status_str = hdrs.get(":status");
          if (!status_str.empty())
            status = std::stoi(status_str);
          break;
        }
        case http::event_type::stream_closed:
          complete = true;
          break;
        case http::event_type::stream_reset:
        case http::event_type::connection_error:
          closed = true;
          break;
        default:
          break;
        }
      }
      if (complete || closed)
        break;

      auto out = ctx.output_begin();
      if (!out.empty())
      {
        auto n = send_bytes(out.data(), out.size());
        if (n > 0)
        {
          ctx.output_end(static_cast<size_t>(n));
          continue;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
          co_return false;
      }

      auto in = ctx.input_begin();
      if (!in.empty())
      {
        auto n = recv_bytes(in.data(), in.size());
        if (n > 0)
        {
          ctx.input_end(static_cast<size_t>(n));
          continue;
        }
        if (n == 0)
        {
          ctx.eof();
          continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK)
          co_return false;
      }

      if (std::chrono::steady_clock::now() >= deadline)
        co_return false;

      co_await sleep_for(std::chrono::milliseconds(5));
    }

    co_return complete && status >= 200 && status < 300;
  }
} // namespace mistral::net
