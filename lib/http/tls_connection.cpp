#include "http/tls_connection.h"

#include <openssl/x509_vfy.h>

#include <arpa/inet.h>
#include <cerrno>
#include <format>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

namespace mistral::net
{
  // ---- init_openssl ----

  void init_openssl()
  {
    SSL_load_error_strings();
    OpenSSL_add_ssl_algorithms();
  }

  // ---- address_info ----

  std::optional<address_info> address_info::resolve(std::string_view host, std::string_view port)
  {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    std::string host_str(host);
    std::string port_str(port);

    addrinfo* result = nullptr;
    int s = getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &result);
    if (s != 0 || !result)
    {
      return std::nullopt;
    }
    return address_info(result);
  }

  address_info::~address_info()
  {
    if (info_)
      freeaddrinfo(info_);
  }

  address_info& address_info::operator=(address_info&& o) noexcept
  {
    if (this != &o)
    {
      if (info_)
        freeaddrinfo(info_);
      info_ = std::exchange(o.info_, nullptr);
    }
    return *this;
  }

  // ---- ssl_context ----

  ssl_context::ssl_context(bool verify_peer)
  {
    const SSL_METHOD* method = TLS_client_method();
    ctx_ = SSL_CTX_new(method);
    if (!ctx_)
    {
      throw std::runtime_error("unable to create SSL context");
    }
    SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION);

    if (verify_peer)
    {
      // OpenSSL's client default is SSL_VERIFY_NONE: without this the
      // handshake completes against any certificate, including a
      // self-signed one presented by a man-in-the-middle.
      SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);

      // System trust store. Honours SSL_CERT_FILE / SSL_CERT_DIR, which
      // is the supported way to trust a private CA (corporate TLS
      // inspection) without a code change.
      if (SSL_CTX_set_default_verify_paths(ctx_) != 1)
      {
        // The destructor does not run when a constructor throws.
        SSL_CTX_free(ctx_);
        ctx_ = nullptr;
        throw std::runtime_error("unable to load the default CA bundle");
      }
    }
    else
    {
      // Explicit opt-out (mcp_server_config::verify_tls): the peer is
      // encrypted to but not authenticated.
      SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
    }

    // Allow SSL_write() to be retried with a different buffer pointer than
    // the original call that returned SSL_ERROR_WANT_WRITE or
    // SSL_ERROR_WANT_READ. The buffer contents must remain the same, but
    // the pointer may change (e.g., due to vector reallocation in the
    // HTTP/2 engine's output buffer). Without this flag, OpenSSL raises
    // SSL_R_BAD_WRITE_RETRY when the pointer differs.
    SSL_CTX_set_mode(ctx_, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  }

  ssl_context::~ssl_context()
  {
    if (ctx_)
      SSL_CTX_free(ctx_);
  }

  ssl_context& ssl_context::operator=(ssl_context&& o) noexcept
  {
    if (this != &o)
    {
      if (ctx_)
        SSL_CTX_free(ctx_);
      ctx_ = std::exchange(o.ctx_, nullptr);
    }
    return *this;
  }

  void ssl_context::enable_h2()
  {
    const unsigned char protos[] = {2, 'h', '2'};
    SSL_CTX_set_alpn_protos(ctx_, protos, sizeof(protos));
  }

  // ---- ssl_handle ----

  ssl_handle::ssl_handle(SSL_CTX* ctx)
  {
    ssl_ = SSL_new(ctx);
    if (!ssl_)
    {
      throw std::runtime_error("unable to create SSL handle");
    }
  }

  ssl_handle::~ssl_handle()
  {
    if (ssl_)
    {
      SSL_shutdown(ssl_);
      SSL_free(ssl_);
    }
  }

  ssl_handle& ssl_handle::operator=(ssl_handle&& o) noexcept
  {
    if (this != &o)
    {
      if (ssl_)
      {
        SSL_shutdown(ssl_);
        SSL_free(ssl_);
      }
      ssl_ = std::exchange(o.ssl_, nullptr);
    }
    return *this;
  }

  namespace
  {
    // Strips the brackets around an IPv6 literal as it appears in a URL
    // authority ("[::1]" -> "::1"). Other hosts are returned unchanged.
    std::string unbracket(std::string_view host)
    {
      if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
      {
        return std::string(host.substr(1, host.size() - 2));
      }
      return std::string(host);
    }

    bool is_ip_literal(const std::string& host)
    {
      in_addr v4{};
      in6_addr v6{};
      return inet_pton(AF_INET, host.c_str(), &v4) == 1 || inet_pton(AF_INET6, host.c_str(), &v6) == 1;
    }
  } // namespace

  void ssl_handle::set_hostname(const std::string& host, bool verify_identity)
  {
    const std::string bare = unbracket(host);
    const bool is_ip = is_ip_literal(bare);

    // SNI carries a DNS name only (RFC 6066 forbids IP literals), and it
    // is not verification: it selects which certificate the server
    // presents, not which one the client accepts.
    if (!is_ip)
    {
      SSL_set_tlsext_host_name(ssl_, bare.c_str());
    }

    if (!verify_identity)
    {
      return;
    }

    // Chain verification alone accepts any trusted certificate for any
    // domain; binding the expected identity is what makes the check
    // meaningful. IP literals need the IP form — the host form matches
    // DNS names only — and MCP endpoints are frequently loopback or LAN
    // addresses.
    //
    // Both go through X509_VERIFY_PARAM rather than the SSL_set1_host()
    // wrapper, which OpenSSL 4.0 deprecates.
    if (is_ip)
    {
      if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_), bare.c_str()) != 1)
      {
        throw std::runtime_error("unable to set the expected IP address for TLS verification");
      }
    }
    else if (X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl_), bare.c_str(), 0) != 1)
    {
      throw std::runtime_error("unable to set the expected host name for TLS verification");
    }
  }

  void ssl_handle::set_fd(int fd)
  {
    SSL_set_fd(ssl_, fd);
  }

  int ssl_handle::connect()
  {
    return SSL_connect(ssl_);
  }

  void ssl_handle::map_error_to_errno(int ssl_error)
  {
    switch (ssl_error) {
      case SSL_ERROR_WANT_READ:
      case SSL_ERROR_WANT_WRITE:
      case SSL_ERROR_WANT_X509_LOOKUP:
        errno = EAGAIN;  // retryable: the caller's poll loop tries again
        break;
      case SSL_ERROR_SYSCALL:
        // The failing syscall set errno itself; only synthesise one
        // when it did not (an unexpected EOF reported as SYSCALL).
        if (errno == 0) {
          errno = EIO;
        }
        break;
      default:
        // Fatal protocol error (SSL_ERROR_SSL and friends): fail fast.
        errno = EIO;
        break;
    }
  }

  std::string_view ssl_handle::alpn_selected() const
  {
    if (!ssl_)
      return {};
    const unsigned char* data = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(ssl_, &data, &len);
    if (data && len > 0)
    {
      return {reinterpret_cast<const char*>(data), len};
    }
    return {};
  }

  // ---- ssl_error_category ----

  const char* ssl_error_category::name() const noexcept
  {
    return "openssl";
  }

  std::string ssl_error_category::message(int ev) const
  {
    char err_buf[256];
    ERR_error_string_n(static_cast<unsigned long>(ev), err_buf, sizeof(err_buf));
    return err_buf;
  }

  const std::error_category& ssl_error_category_instance()
  {
    static ssl_error_category instance;
    return instance;
  }

  // ---- tls_connection ----

  namespace
  {
    void apply_socket_options(int sock)
    {
      // Disable Nagle's algorithm — critical for HTTP/2 where we send
      // small control frames (WINDOW_UPDATE, SETTINGS_ACK) that must
      // not be delayed.
      int yes = 1;
      setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));

#if defined(__APPLE__)
      int value = 1;
      if (setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &value, sizeof(value)) < 0)
      {
        std::cerr << "[http] Failed to enable SO_NOSIGPIPE" << std::endl;
      }
#else
      // Linux has no SO_NOSIGPIPE, and MSG_NOSIGNAL is a per-send() flag
      // that OpenSSL's default socket BIO cannot pass (SSL_write() ends
      // up in a plain write()). SIGPIPE is therefore ignored process-wide
      // at every entry point (src/main.cpp, src/tui_main.cpp,
      // src/mcp_connect_sim.cpp, test/doctest_main.cpp); writing to a
      // peer that has gone away then returns EPIPE, which
      // ssl_handle::map_error_to_errno() preserves for SSL_ERROR_SYSCALL
      // and http_write_task treats as connection_closed.
      //
      // Do not call signal() here: this runs per connection, and the
      // signal disposition is process-global state.
#endif
    }
  } // namespace

  void tls_connection::attach_connected(dripcore::socket sock, std::string_view host)
  {
    // The socket arrives already connected and non-blocking (see
    // tcp_connect_task.h) and never leaves non-blocking mode: the TLS
    // handshake is driven by tls_handshake() there via
    // readable()/writable().
    sock_.emplace(std::move(sock));
    apply_socket_options(sock_->platform_handle());

    ssl_ctx_.enable_h2();
    ssl_ = ssl_handle(ssl_ctx_.get());

    std::string host_str(host);
    ssl_.set_hostname(host_str);
    ssl_.set_fd(sock_->platform_handle());
  }

  void tls_connection::verify_alpn()
  {
    auto alpn = ssl_.alpn_selected();
    if (alpn != "h2")
    {
      throw std::runtime_error(std::format("expected ALPN 'h2', got '{}'", alpn));
    }
  }

  std::pair<std::string, std::error_code> tls_connection::get_ssl_error_details()
  {
    unsigned long ssl_err = ERR_get_error();
    if (ssl_err == 0)
    {
      // Fallback to errno if no SSL error in queue
      return {"SSL error (no details)", std::make_error_code(static_cast<std::errc>(errno))};
    }
    else
    {
      char err_buf[256];
      ERR_error_string_n(ssl_err, err_buf, sizeof(err_buf));
      return {
        std::string("SSL error: ") + err_buf, std::error_code(static_cast<int>(ssl_err), ssl_error_category_instance())
      };
    }
  }

} // namespace mistral::net
