#ifndef MISTRAL_TEST_TLS_TEST_SERVER_H
#define MISTRAL_TEST_TLS_TEST_SERVER_H

// Shared offline TLS/PKI fixtures for tests:
//   - loopback_listener / closed_loopback_port: ephemeral loopback sockets
//   - test_pki: a throwaway CA plus DNS/IP leaf certificates
//   - tls_test_server: a one-shot TLS listener that completes a handshake
//   - scoped_env: set/restore an environment variable (SSL_CERT_FILE)
//
// Everything is header-only and inline so several test translation units
// can include it without duplicate symbols.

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

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace mistral::test
{
  // Loopback listener on an ephemeral port.
  class loopback_listener
  {
  public:
    loopback_listener()
    {
      fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
      if (fd_ < 0)
        throw std::runtime_error("socket failed");
      int yes = 1;
      setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = 0;
      if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        throw std::runtime_error("bind failed");
      if (::listen(fd_, 4) != 0)
        throw std::runtime_error("listen failed");
      socklen_t len = sizeof(addr);
      ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
      port_ = ntohs(addr.sin_port);
    }
    ~loopback_listener()
    {
      if (fd_ >= 0)
        ::close(fd_);
    }
    loopback_listener(const loopback_listener&) = delete;
    loopback_listener& operator=(const loopback_listener&) = delete;

    int fd_ = -1;
    uint16_t port_ = 0;
  };

  // A port on loopback that nothing listens on (bind, read the port,
  // close). Connecting to it is refused promptly and deterministically.
  inline uint16_t closed_loopback_port()
  {
    loopback_listener l;
    return l.port_; // listener closes on scope exit
  }

  // ---- Test PKI ----
  //
  // A throwaway CA plus two leaf certificates signed by it: one with a
  // DNS SAN (localhost), one with an IP SAN (127.0.0.1). Generated at
  // test time, so no key material is checked in and nothing expires.

  inline EVP_PKEY* generate_rsa_key()
  {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!ctx)
      throw std::runtime_error("EVP_PKEY_CTX_new_id failed");
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen_init(ctx) != 1 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) != 1 ||
        EVP_PKEY_keygen(ctx, &key) != 1)
    {
      EVP_PKEY_CTX_free(ctx);
      throw std::runtime_error("RSA key generation failed");
    }
    EVP_PKEY_CTX_free(ctx);
    return key;
  }

  inline void add_extension(X509* cert, int nid, const char* value)
  {
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, nullptr, nid, value);
    if (!ext)
      throw std::runtime_error("X509V3_EXT_conf_nid failed");
    X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
  }

  // Self-signed when issuer is null, otherwise signed by issuer/issuer_key.
  inline X509* make_certificate(
    EVP_PKEY* subject_key,
    const char* common_name,
    long serial,
    X509* issuer,
    EVP_PKEY* issuer_key,
    const char* san,
    bool is_ca)
  {
    X509* cert = X509_new();
    if (!cert)
      throw std::runtime_error("X509_new failed");
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 60L * 60 * 24 * 365);
    if (X509_set_pubkey(cert, subject_key) != 1)
      throw std::runtime_error("X509_set_pubkey failed");

    // Built separately rather than through X509_get_subject_name(): that
    // getter returns const in OpenSSL 4.0, and filling in entries needs a
    // mutable name. X509_set_subject_name() takes a const name in both
    // 3.x and 4.0.
    X509_NAME* name = X509_NAME_new();
    if (!name)
      throw std::runtime_error("X509_NAME_new failed");
    X509_NAME_add_entry_by_txt(
      name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(common_name), -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_set_issuer_name(cert, issuer ? X509_get_subject_name(issuer) : name);
    X509_NAME_free(name);

    if (is_ca)
      add_extension(cert, NID_basic_constraints, "critical,CA:TRUE");
    if (san)
      add_extension(cert, NID_subject_alt_name, san);

    if (X509_sign(cert, issuer_key, EVP_sha256()) == 0)
      throw std::runtime_error("X509_sign failed");
    return cert;
  }

  // PEM file in a temp path, removed on destruction.
  class temp_pem_file
  {
  public:
    explicit temp_pem_file(X509* cert)
    {
      char path[] = "/tmp/mistral-cli-test-ca-XXXXXX";
      int fd = ::mkstemp(path);
      if (fd < 0)
        throw std::runtime_error("mkstemp failed");
      path_ = path;
      FILE* f = ::fdopen(fd, "w");
      if (!f)
      {
        ::close(fd);
        throw std::runtime_error("fdopen failed");
      }
      PEM_write_X509(f, cert);
      ::fclose(f);
    }
    ~temp_pem_file()
    {
      if (!path_.empty())
        ::unlink(path_.c_str());
    }
    temp_pem_file(const temp_pem_file&) = delete;
    temp_pem_file& operator=(const temp_pem_file&) = delete;

    const std::string& path() const
    {
      return path_;
    }

  private:
    std::string path_;
  };

  class test_pki
  {
  public:
    test_pki()
    {
      ca_key_ = generate_rsa_key();
      ca_cert_ = make_certificate(ca_key_, "mistral-cli test CA", 1, nullptr, ca_key_, nullptr, true);
      leaf_key_ = generate_rsa_key();
      dns_cert_ = make_certificate(leaf_key_, "localhost", 2, ca_cert_, ca_key_, "DNS:localhost", false);
      ip_cert_ = make_certificate(leaf_key_, "127.0.0.1", 3, ca_cert_, ca_key_, "IP:127.0.0.1", false);
      ca_file_ = std::make_unique<temp_pem_file>(ca_cert_);
    }
    ~test_pki()
    {
      ca_file_.reset();
      if (ip_cert_)
        X509_free(ip_cert_);
      if (dns_cert_)
        X509_free(dns_cert_);
      if (ca_cert_)
        X509_free(ca_cert_);
      if (leaf_key_)
        EVP_PKEY_free(leaf_key_);
      if (ca_key_)
        EVP_PKEY_free(ca_key_);
    }
    test_pki(const test_pki&) = delete;
    test_pki& operator=(const test_pki&) = delete;

    X509* dns_cert() const
    {
      return dns_cert_;
    }
    X509* ip_cert() const
    {
      return ip_cert_;
    }
    EVP_PKEY* leaf_key() const
    {
      return leaf_key_;
    }
    const std::string& ca_file() const
    {
      return ca_file_->path();
    }

  private:
    EVP_PKEY* ca_key_ = nullptr;
    EVP_PKEY* leaf_key_ = nullptr;
    X509* ca_cert_ = nullptr;
    X509* dns_cert_ = nullptr;
    X509* ip_cert_ = nullptr;
    std::unique_ptr<temp_pem_file> ca_file_;
  };

  // One-shot TLS listener: accepts a single connection, completes the
  // handshake with the given certificate, then closes. The client under
  // test only needs the handshake, so no HTTP is spoken.
  class tls_test_server
  {
  public:
    tls_test_server(X509* cert, EVP_PKEY* key)
    {
      listener_ = make_listener(port_);
      ctx_ = SSL_CTX_new(TLS_server_method());
      if (!ctx_)
        throw std::runtime_error("SSL_CTX_new failed");
      if (SSL_CTX_use_certificate(ctx_, cert) != 1 || SSL_CTX_use_PrivateKey(ctx_, key) != 1)
      {
        SSL_CTX_free(ctx_);
        ctx_ = nullptr;
        throw std::runtime_error("unable to install the test certificate");
      }
      thread_ = std::thread([this] { serve_once(); });
    }

    ~tls_test_server()
    {
      if (thread_.joinable())
        thread_.join();
      if (ctx_)
        SSL_CTX_free(ctx_);
      if (listener_ >= 0)
        ::close(listener_);
    }

    tls_test_server(const tls_test_server&) = delete;
    tls_test_server& operator=(const tls_test_server&) = delete;

    uint16_t port() const
    {
      return port_;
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
      // Bounded so a client that stalls cannot hang the join().
      timeval tv{5, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

      SSL* ssl = SSL_new(ctx_);
      if (!ssl)
      {
        ::close(fd);
        return;
      }
      SSL_set_fd(ssl, fd);
      if (SSL_accept(ssl) == 1)
      {
        // Read until the client closes, so the test's teardown does not
        // race the handshake.
        char buf[256];
        while (SSL_read(ssl, buf, sizeof(buf)) > 0)
        {
        }
      }
      SSL_shutdown(ssl);
      SSL_free(ssl);
      ::close(fd);
    }

    int listener_ = -1;
    uint16_t port_ = 0;
    SSL_CTX* ctx_ = nullptr;
    std::thread thread_;
  };

  // Sets an environment variable for the lifetime of the object and
  // restores the previous value afterwards. Used to point OpenSSL's
  // default verify paths at the test CA.
  class scoped_env
  {
  public:
    scoped_env(const char* name, const std::string& value) : name_(name)
    {
      if (const char* previous = std::getenv(name))
      {
        had_previous_ = true;
        previous_ = previous;
      }
      ::setenv(name, value.c_str(), 1);
    }
    ~scoped_env()
    {
      if (had_previous_)
        ::setenv(name_.c_str(), previous_.c_str(), 1);
      else
        ::unsetenv(name_.c_str());
    }
    scoped_env(const scoped_env&) = delete;
    scoped_env& operator=(const scoped_env&) = delete;

  private:
    std::string name_;
    std::string previous_;
    bool had_previous_ = false;
  };
} // namespace mistral::test

#endif // MISTRAL_TEST_TLS_TEST_SERVER_H
