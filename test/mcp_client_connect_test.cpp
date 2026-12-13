#include "doctest/doctest.h"
#include "mcp/mcp_client.h"
#include "tls_test_server.h"

#include <dripcore/scheduler.h>
#include <dripcore/task.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

using namespace mistral::test;

namespace
{
  struct connect_outcome
  {
    bool connected = false;
    std::string error;
  };

  // Runs one mcp_client::connect() against url on a fresh scheduler.
  connect_outcome try_connect(const std::string& url, bool verify_tls)
  {
    connect_outcome outcome;

    class connect_task : public dripcore::task
    {
    public:
      connect_task(std::string url, bool verify_tls, connect_outcome& outcome)
        : url_(std::move(url)), verify_tls_(verify_tls), outcome_(outcome)
      {
      }
      dripcore::awaitable<> body() override
      {
        mistral::mcp::mcp_client client(url_, std::chrono::seconds{5}, verify_tls_);
        outcome_.connected = co_await client.connect();
        outcome_.error = client.last_connect_error();
        co_return;
      }

    private:
      std::string url_;
      bool verify_tls_;
      connect_outcome& outcome_;
    };

    dripcore::scheduler scheduler;
    scheduler.spawn<connect_task>(url, verify_tls, outcome);
    scheduler.run();
    return outcome;
  }
} // namespace

TEST_CASE("mcp_client: connects to a loopback listener (http)" * doctest::timeout(5))
{
  loopback_listener listener;
  dripcore::scheduler scheduler;
  std::atomic<bool> connected{false};

  class connect_task : public dripcore::task
  {
  public:
    connect_task(const std::string& url, std::atomic<bool>& connected)
      : url_(url), connected_(connected)
    {
    }
    dripcore::awaitable<> body() override
    {
      mistral::mcp::mcp_client client(url_, std::chrono::seconds{5});
      connected_ = co_await client.connect();
      co_return;
    }
  private:
    std::string url_;
    std::atomic<bool>& connected_;
  };

  scheduler.spawn<connect_task>(
    "http://127.0.0.1:" + std::to_string(listener.port_) + "/mcp", connected);
  scheduler.run();

  CHECK(connected.load());
}

TEST_CASE("mcp_client: refused connection fails promptly" * doctest::timeout(5))
{
  auto port = closed_loopback_port();
  dripcore::scheduler scheduler;
  std::atomic<bool> connected{true};
  std::atomic<bool> has_error{false};

  class connect_task : public dripcore::task
  {
  public:
    connect_task(const std::string& url, std::atomic<bool>& connected, std::atomic<bool>& has_error)
      : url_(url), connected_(connected), has_error_(has_error)
    {
    }
    dripcore::awaitable<> body() override
    {
      mistral::mcp::mcp_client client(url_, std::chrono::seconds{5});
      connected_ = co_await client.connect();
      has_error_ = !client.last_connect_error().empty();
      co_return;
    }
  private:
    std::string url_;
    std::atomic<bool>& connected_;
    std::atomic<bool>& has_error_;
  };

  auto start = std::chrono::steady_clock::now();
  scheduler.spawn<connect_task>(
    "http://127.0.0.1:" + std::to_string(port) + "/mcp", connected, has_error);
  scheduler.run();
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - start);

  CHECK(!connected.load());
  CHECK(has_error.load());
  CHECK(elapsed.count() < 1000); // refused, not hung
}

// ---- TLS peer verification ----
//
// The certificate chain is validated against the system trust store and
// the peer identity (DNS name or IP SAN) is bound to the host actually
// contacted. These tests run offline against a loopback TLS listener.

TEST_CASE("mcp_client: https rejects an untrusted certificate" * doctest::timeout(30))
{
  test_pki pki;
  tls_test_server server(pki.ip_cert(), pki.leaf_key());

  auto outcome = try_connect("https://127.0.0.1:" + std::to_string(server.port()) + "/mcp", true);

  CHECK_FALSE(outcome.connected);
  CHECK(outcome.error.find("certificate verify failed") != std::string::npos);
}

TEST_CASE("mcp_client: verify_tls=false accepts a self-signed certificate" * doctest::timeout(30))
{
  test_pki pki;
  tls_test_server server(pki.ip_cert(), pki.leaf_key());

  auto outcome = try_connect("https://127.0.0.1:" + std::to_string(server.port()) + "/mcp", false);

  CHECK(outcome.connected);
  CHECK(outcome.error.empty());
}

TEST_CASE("mcp_client: trusted CA with a matching DNS SAN connects" * doctest::timeout(30))
{
  test_pki pki;
  scoped_env cert_file("SSL_CERT_FILE", pki.ca_file());
  tls_test_server server(pki.dns_cert(), pki.leaf_key());

  auto outcome = try_connect("https://localhost:" + std::to_string(server.port()) + "/mcp", true);

  CHECK(outcome.connected);
}

TEST_CASE("mcp_client: trusted CA with a mismatched IP identity is rejected" * doctest::timeout(30))
{
  test_pki pki;
  scoped_env cert_file("SSL_CERT_FILE", pki.ca_file());
  // DNS-only SAN: connecting to the IP literal must not be accepted,
  // even though the chain itself is trusted.
  tls_test_server server(pki.dns_cert(), pki.leaf_key());

  auto outcome = try_connect("https://127.0.0.1:" + std::to_string(server.port()) + "/mcp", true);

  CHECK_FALSE(outcome.connected);
  CHECK(outcome.error.find("IP address mismatch") != std::string::npos);
}

TEST_CASE("mcp_client: trusted CA with a matching IP SAN connects" * doctest::timeout(30))
{
  test_pki pki;
  scoped_env cert_file("SSL_CERT_FILE", pki.ca_file());
  tls_test_server server(pki.ip_cert(), pki.leaf_key());

  auto outcome = try_connect("https://127.0.0.1:" + std::to_string(server.port()) + "/mcp", true);

  CHECK(outcome.connected);
}