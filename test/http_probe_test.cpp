#include "doctest/doctest.h"
#include "http/http_probe.h"
#include "tls_test_server.h"

#include <dripcore/scheduler.h>
#include <dripcore/task.h>

#include <openssl/ssl.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

using namespace mistral::test;

namespace
{
  // One-shot HTTP stub server: accepts a single connection, reads the
  // request head, and replies with the configured response. Optionally
  // wraps the connection in TLS. A non-zero delay_ms holds the response
  // back (used to exercise the probe's timeout).
  class http_stub_server
  {
  public:
    explicit http_stub_server(std::string response, int delay_ms = 0)
      : response_(std::move(response)), delay_ms_(delay_ms)
    {
      listener_ = make_listener(port_);
      thread_ = std::thread([this] { serve_once(); });
    }

    http_stub_server(std::string response, X509* cert, EVP_PKEY* key)
      : response_(std::move(response))
    {
      listener_ = make_listener(port_);
      ctx_ = SSL_CTX_new(TLS_server_method());
      if (!ctx_ || SSL_CTX_use_certificate(ctx_, cert) != 1 || SSL_CTX_use_PrivateKey(ctx_, key) != 1)
      {
        if (ctx_)
          SSL_CTX_free(ctx_);
        ctx_ = nullptr;
        ::close(listener_);
        throw std::runtime_error("unable to install the test certificate");
      }
      thread_ = std::thread([this] { serve_once(); });
    }

    ~http_stub_server()
    {
      if (thread_.joinable())
        thread_.join();
      if (ctx_)
        SSL_CTX_free(ctx_);
      if (listener_ >= 0)
        ::close(listener_);
    }

    http_stub_server(const http_stub_server&) = delete;
    http_stub_server& operator=(const http_stub_server&) = delete;

    uint16_t port() const
    {
      return port_;
    }

    std::string request() const
    {
      std::lock_guard<std::mutex> lock(request_mutex_);
      return request_;
    }

  private:
    static int make_listener(uint16_t& port)
    {
      int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0)
        throw std::runtime_error("socket failed");
      int yes = 1;
      setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = 0;
      if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 4) != 0)
      {
        ::close(fd);
        throw std::runtime_error("bind/listen failed");
      }
      socklen_t len = sizeof(addr);
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
      port = ntohs(addr.sin_port);
      return fd;
    }

    void serve_once()
    {
      pollfd p{listener_, POLLIN, 0};
      if (::poll(&p, 1, 5000) <= 0)
        return;
      int fd = ::accept(listener_, nullptr, nullptr);
      if (fd < 0)
        return;
      timeval tv{5, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

      SSL* ssl = nullptr;
      if (ctx_)
      {
        ssl = SSL_new(ctx_);
        if (!ssl)
        {
          ::close(fd);
          return;
        }
        SSL_set_fd(ssl, fd);
        if (SSL_accept(ssl) != 1)
        {
          SSL_free(ssl);
          ::close(fd);
          return;
        }
      }

      // Read the request head (until the blank line) or EOF/timeout.
      std::string req;
      char buf[2048];
      while (true)
      {
        int n = ssl ? SSL_read(ssl, buf, sizeof(buf)) : static_cast<int>(::read(fd, buf, sizeof(buf)));
        if (n <= 0)
          break;
        req.append(buf, static_cast<size_t>(n));
        if (req.find("\r\n\r\n") != std::string::npos)
          break;
      }
      {
        std::lock_guard<std::mutex> lock(request_mutex_);
        request_ = std::move(req);
      }

      if (delay_ms_ > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));

      if (!response_.empty())
      {
        if (ssl)
          SSL_write(ssl, response_.data(), static_cast<int>(response_.size()));
        else
          ::send(fd, response_.data(), response_.size(), MSG_NOSIGNAL);
      }

      if (ssl)
      {
        SSL_shutdown(ssl);
        SSL_free(ssl);
      }
      ::close(fd);
    }

    int listener_ = -1;
    uint16_t port_ = 0;
    SSL_CTX* ctx_ = nullptr;
    std::string response_;
    int delay_ms_ = 0;
    mutable std::mutex request_mutex_;
    std::string request_;
    std::thread thread_;
  };

  // Runs one http_probe::probe() against url on a fresh scheduler.
  bool probe_once(const std::string& url, std::chrono::milliseconds timeout)
  {
    bool result = false;

    class probe_task : public dripcore::task
    {
    public:
      probe_task(std::string url, std::chrono::milliseconds timeout, bool& result)
        : url_(std::move(url)), timeout_(timeout), result_(result)
      {
      }
      dripcore::awaitable<> body() override
      {
        mistral::net::http_probe probe;
        result_ = co_await probe.probe(url_, timeout_);
        co_return;
      }

    private:
      std::string url_;
      std::chrono::milliseconds timeout_;
      bool& result_;
    };

    dripcore::scheduler scheduler;
    scheduler.spawn<probe_task>(url, timeout, result);
    scheduler.run();
    return result;
  }
} // namespace

TEST_CASE("http_probe: plaintext 200 is reachable" * doctest::timeout(10))
{
  http_stub_server server("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
  auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/";

  CHECK(probe_once(url, std::chrono::seconds(5)));

  // The request is a real HTTP/1.1 GET with the authority as Host.
  auto request = server.request();
  CHECK(request.find("GET / HTTP/1.1") != std::string::npos);
  CHECK(request.find("Host: 127.0.0.1:" + std::to_string(server.port())) != std::string::npos);
  CHECK(request.find("Connection: close") != std::string::npos);
}

TEST_CASE("http_probe: non-2xx is not reachable" * doctest::timeout(10))
{
  http_stub_server server("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
  auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/";

  CHECK_FALSE(probe_once(url, std::chrono::seconds(5)));
}

TEST_CASE("http_probe: refused connection is not reachable" * doctest::timeout(10))
{
  auto port = closed_loopback_port();
  auto url = "http://127.0.0.1:" + std::to_string(port) + "/";

  CHECK_FALSE(probe_once(url, std::chrono::seconds(5)));
}

TEST_CASE("http_probe: invalid or unsupported URLs are not reachable" * doctest::timeout(5))
{
  CHECK_FALSE(probe_once("not a url", std::chrono::seconds(1)));
  CHECK_FALSE(probe_once("ftp://127.0.0.1/", std::chrono::seconds(1)));
  CHECK_FALSE(probe_once("http:///nohost", std::chrono::seconds(1)));
}

TEST_CASE("http_probe: https with a trusted certificate is reachable" * doctest::timeout(30))
{
  test_pki pki;
  scoped_env cert_file("SSL_CERT_FILE", pki.ca_file());
  http_stub_server server(
    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok", pki.ip_cert(), pki.leaf_key());
  auto url = "https://127.0.0.1:" + std::to_string(server.port()) + "/";

  CHECK(probe_once(url, std::chrono::seconds(5)));
}

TEST_CASE("http_probe: https rejects an untrusted certificate" * doctest::timeout(30))
{
  test_pki pki;
  http_stub_server server(
    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok", pki.ip_cert(), pki.leaf_key());
  auto url = "https://127.0.0.1:" + std::to_string(server.port()) + "/";

  CHECK_FALSE(probe_once(url, std::chrono::seconds(5)));
}

TEST_CASE("http_probe: a server that never responds times out" * doctest::timeout(10))
{
  http_stub_server server("", 1000); // accept, read request, wait, then close
  auto url = "http://127.0.0.1:" + std::to_string(server.port()) + "/";

  CHECK_FALSE(probe_once(url, std::chrono::milliseconds(300)));
}
