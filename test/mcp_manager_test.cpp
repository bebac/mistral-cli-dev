#include "agent/agent_system.h"
#include "agent/policy_engine.h"
#include "agent/tool_registry.h"
#include "http/tls_connection.h"
#include "mcp/mcp_client.h"
#include "mcp/mcp_manager.h"
#include "mcp/mcp_tool.h"
#include <doctest/doctest.h>

#include "common/process_manager.h"

#include <dripcore/executor.h>
#include <dripcore/scheduler.h>
#include <dripcore/sleep_awaiter.h>
#include <dripcore/socket.h>
#include <dripcore/task.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <format>
#include <iostream>
#include <map>
#include <string>

// The live test below needs the Storybook dev server; its helpers are
// compiled only when MISTRAL_ENABLE_LIVE_MCP_TESTS is ON.
#ifdef MISTRAL_ENABLE_LIVE_MCP_TESTS

namespace
{
  bool storybook_server_available()
  {
    try
    {
      auto addr = mistral::net::address_info::resolve("127.0.0.1", "6006");
      if (!addr)
      {
        return false;
      }
      for (auto* res : *addr)
      {
        try
        {
          dripcore::socket sock{res->ai_family, res->ai_socktype, res->ai_protocol};
          sock.connect(res->ai_addr, res->ai_addrlen);
          return true;
        }
        catch (...)
        {
          // Try the next resolved address.
        }
      }
      return false;
    }
    catch (...)
    {
      return false;
    }
  }

  class mcp_manager_live_task : public dripcore::task
  {
  public:
    mcp_manager_live_task(nlohmann::ordered_json& out, std::string& err) : out_(out), err_(err)
    {
    }

    dripcore::awaitable<> body() override
    {
      try
      {
        auto& mgr = mistral::mcp::mcp_manager::instance();
        mistral::agent::mcp_server_config storybook_cfg;
        storybook_cfg.url = "http://127.0.0.1:6006/mcp";
        mgr.configure({{"storybook", storybook_cfg}});

        auto result = co_await mgr.connect("storybook");
        out_ = result;

        // End-to-end: dispatch a tool through the global registry,
        // which the manager registered the mcp_tool bridges into.
        nlohmann::ordered_json tool_call = {
          {"function", {{"name", "get-storybook-story-instructions"}, {"arguments", "{}"}}}
        };
        auto call = co_await mistral::agent::agent_system::instance().global_tools().dispatch(tool_call);
        out_["call_ok"] = call.contains("content");

        // Policy: an "mcp:storybook" TOOL rule covers the connected
        // server's tools.
        mistral::agent::policy_engine policy;
        policy.load_configuration(
          mistral::agent::json{
            {"default", "deny"},
            {"allow", mistral::agent::json::array({mistral::agent::json{{"type", "tool"}, {"tool", "mcp:storybook"}}})}
          }
        );
        mistral::agent::policy_context ctx{
          .tool_name = "stories-preview", .tool_arguments = mistral::agent::json::object(), .working_directory = "."
        };
        auto decision = policy.evaluate(ctx);
        out_["policy_allows"] = decision.decision == mistral::agent::policy_decision::ALLOW;
      }
      catch (const std::exception& e)
      {
        err_ = e.what();
      }
      co_return;
    }

  private:
    nlohmann::ordered_json& out_;
    std::string& err_;
  };
} // namespace

#endif // MISTRAL_ENABLE_LIVE_MCP_TESTS

TEST_CASE("mcp_tool: forwards remote schema verbatim")
{
  nlohmann::ordered_json schema;
  schema["type"] = "object";
  schema["$schema"] = "http://json-schema.org/draft-07/schema#";
  schema["properties"] = {
    {"stories",
     {{"type", "array"},
      {"items",
       {{"anyOf",
         nlohmann::ordered_json::array(
           {{{"type", "object"}, {"required", nlohmann::ordered_json::array({"storyId"})}},
            {{"type", "object"}, {"required", nlohmann::ordered_json::array({"exportName"})}}}
         )}}}}}
  };
  schema["required"] = nlohmann::ordered_json::array({"stories"});

  auto client = std::make_shared<mistral::mcp::mcp_client>("http://127.0.0.1:1/mcp");
  mistral::mcp::mcp_tool tool(client, "stories-preview", "Get preview URLs", schema);

  auto s = tool.get_schema("stories-preview", false);
  REQUIRE(s.contains("function"));
  CHECK(s["function"]["name"] == "stories-preview");
  CHECK(s["function"]["description"] == "Get preview URLs");
  // Verbatim passthrough, including $schema and anyOf unions.
  CHECK(s["function"]["parameters"] == schema);

  // Clone preserves the bridge. This schema (free-form anyOf objects)
  // cannot be normalized to strict form, so the tool stays non-strict
  // and the schema is passed through verbatim.
  auto cloned = tool.clone();
  CHECK(cloned->supports_strict() == false);
  auto s2 = cloned->get_schema("stories-preview", true);
  CHECK(s2["function"]["parameters"] == schema);
  CHECK(s2["function"].contains("strict") == false);
}

TEST_CASE("mcp_manager: configure and status without connection")
{
  auto& mgr = mistral::mcp::mcp_manager::instance();
  mistral::agent::mcp_server_config cfg_a;
  cfg_a.url = "http://127.0.0.1:1/mcp";
  mistral::agent::mcp_server_config cfg_b;
  cfg_b.url = "http://127.0.0.1:2/mcp";
  mgr.configure({{"a", cfg_a}, {"b", cfg_b}});

  auto status = mgr.status();
  REQUIRE(status.size() == 2);
  CHECK(status[0]["name"] == "a");
  CHECK(status[0]["url"] == "http://127.0.0.1:1/mcp");
  CHECK(status[0]["connected"] == false);
  CHECK(status[1]["name"] == "b");
  CHECK(mgr.tool_names("*").empty());
  CHECK(mgr.tool_names("a").empty());
  CHECK(mgr.instructions().empty());

  // server_names() mirrors the configured set (used for /mcp completion).
  auto names = mgr.server_names();
  REQUIRE(names.size() == 2);
  CHECK(names[0] == "a");
  CHECK(names[1] == "b");
}

#ifdef MISTRAL_ENABLE_LIVE_MCP_TESTS

TEST_CASE("mcp_manager: live connect registers tools and dispatches")
{
  if (!storybook_server_available())
  {
    std::cout << "  (skipping: storybook dev server not on 127.0.0.1:6006)\n";
    return;
  }

  nlohmann::ordered_json result;
  std::string error;
  dripcore::scheduler scheduler;
  scheduler.spawn<mcp_manager_live_task>(result, error);
  scheduler.run();

  REQUIRE(error.empty());
  REQUIRE(result.contains("connected"));
  CHECK(result["connected"] == true);
  CHECK(result["tools"] == 4);
  CHECK(result["call_ok"] == true);
  CHECK(result["policy_allows"] == true);

  // The manager registered the tools under their remote names.
  auto& mgr = mistral::mcp::mcp_manager::instance();
  auto names = mgr.tool_names("*");
  REQUIRE(names.size() == 4);
  CHECK(names[0] == "stories-preview");
}

#endif // MISTRAL_ENABLE_LIVE_MCP_TESTS

namespace
{
  // Loopback TCP stub that answers every request with a minimal
  // HTTP/1.1 200 response, so mcp_manager's http_check() succeeds.
  // Opened on demand (delayed_open_task) to simulate a dependency
  // that is down and then comes up.
  struct stub_server
  {
    int fd = -1;
    uint16_t port = 0;
    std::atomic<bool> stop{false};

    void open_on(uint16_t p)
    {
      port = p;
      stop = false;
      fd = ::socket(AF_INET, SOCK_STREAM, 0);
      int yes = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(p);
      if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 4) != 0)
      {
        ::close(fd);
        fd = -1;
        return;
      }
      ::fcntl(fd, F_SETFL, O_NONBLOCK);
    }

    void close()
    {
      stop = true;
      if (fd >= 0)
      {
        ::close(fd);
        fd = -1;
      }
    }
  };

  // A loopback port that nothing listens on right now (bind, read the
  // port, close) — connecting to it is refused promptly.
  uint16_t closed_loopback_port()
  {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
  }

  class stub_accept_task : public dripcore::task
  {
  public:
    explicit stub_accept_task(stub_server& srv) : srv_(srv)
    {
    }

  protected:
    dripcore::awaitable<> body() override
    {
      while (!srv_.stop.load())
      {
        int c = ::accept(srv_.fd, nullptr, nullptr);
        if (c >= 0)
        {
          // Drain the request (short recv timeout), then answer and
          // close, so the response is not RST-discarded with unread
          // request data.
          timeval tv{0, 200000};
          ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
          char buf[2048];
          while (::read(c, buf, sizeof(buf)) > 0)
          {
          }
          static const char resp[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
          ::send(c, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
          ::close(c);
        }
        else
        {
          co_await dripcore::sleep_awaiter{dripcore::executor::current(), nullptr, std::chrono::milliseconds(10)};
        }
      }
      co_return;
    }

  private:
    stub_server& srv_;
  };

  class delayed_open_task : public dripcore::task
  {
  public:
    delayed_open_task(stub_server& srv, uint16_t port, int delay_ms) : srv_(srv), port_(port), delay_ms_(delay_ms)
    {
    }

  protected:
    dripcore::awaitable<> body() override
    {
      co_await dripcore::sleep_awaiter{dripcore::executor::current(), nullptr, std::chrono::milliseconds(delay_ms_)};
      if (!srv_.stop.load())
      {
        srv_.open_on(port_);
        if (srv_.fd >= 0)
        {
          dripcore::executor::current()->spawn<stub_accept_task>(srv_);
        }
      }
      co_return;
    }

  private:
    stub_server& srv_;
    uint16_t port_;
    int delay_ms_;
  };

  // Drives connect() through three preflight phases against stub
  // servers that come up shortly after each connect starts:
  //   1. check_url down, no session   -> start_command started tracked
  //   2. check_url down, session runs -> session reused, not duplicated
  //   3. check_url down, session dead -> name freed, process restarted
  class preflight_scenario_task : public dripcore::task
  {
  public:
    preflight_scenario_task(
      mistral::mcp::mcp_manager& mgr,
      mistral::common::process_manager& pm,
      stub_server& s1,
      stub_server& s2,
      stub_server& s3,
      nlohmann::ordered_json& out,
      std::string& err
    )
      : mgr_(mgr), pm_(pm), s1_(s1), s2_(s2), s3_(s3), out_(out), err_(err)
    {
    }

  protected:
    dripcore::awaitable<> body() override
    {
      try
      {
        auto make_cfg = [](uint16_t port) {
          mistral::agent::mcp_server_config cfg;
          // stdio "server" that exits immediately: the MCP handshake
          // fails fast, but the preflight has already run by then.
          cfg.command = "true";
          cfg.check_url = std::format("http://127.0.0.1:{}", port);
          cfg.start_command = {"sleep", "30"};
          cfg.process_name = "sb-test";
          return cfg;
        };
        auto* exec = dripcore::executor::current();

        // Phase 1: check_url down -> preflight starts a tracked session.
        uint16_t p1 = closed_loopback_port();
        mgr_.configure({{"sb", make_cfg(p1)}});
        exec->spawn<delayed_open_task>(s1_, p1, 300);
        out_["r1"] = co_await mgr_.connect("sb");
        if (auto* s = pm_.find("sb-test"))
        {
          out_["pid1"] = s->sub.pid();
        }
        out_["count1"] = pm_.session_count();
        if (!pm_.list().empty())
        {
          out_["list1"] = nlohmann::ordered_json{
            {"id", pm_.list()[0].id}, {"running", pm_.list()[0].running}, {"command", pm_.list()[0].command}
          };
        }

        // Phase 2: check_url down again, session still running.
        s1_.close();
        uint16_t p2 = closed_loopback_port();
        mgr_.configure({{"sb", make_cfg(p2)}});
        exec->spawn<delayed_open_task>(s2_, p2, 300);
        out_["r2"] = co_await mgr_.connect("sb");
        if (auto* s = pm_.find("sb-test"))
        {
          out_["pid2"] = s->sub.pid();
        }
        out_["count2"] = pm_.session_count();

        // Phase 3: session killed (exited) -> restarted under same id.
        s2_.close();
        pm_.kill("sb-test");
        uint16_t p3 = closed_loopback_port();
        mgr_.configure({{"sb", make_cfg(p3)}});
        exec->spawn<delayed_open_task>(s3_, p3, 300);
        out_["r3"] = co_await mgr_.connect("sb");
        if (auto* s = pm_.find("sb-test"))
        {
          out_["pid3"] = s->sub.pid();
        }
        out_["count3"] = pm_.session_count();

        pm_.kill_all();
        s1_.close();
        s2_.close();
        s3_.close();
      }
      catch (const std::exception& e)
      {
        err_ = e.what();
      }
      co_return;
    }

  private:
    mistral::mcp::mcp_manager& mgr_;
    mistral::common::process_manager& pm_;
    stub_server& s1_;
    stub_server& s2_;
    stub_server& s3_;
    nlohmann::ordered_json& out_;
    std::string& err_;
  };
} // namespace

TEST_CASE("mcp_manager: preflight with process_name runs start_command as a tracked session" * doctest::timeout(30))
{
  ::signal(SIGPIPE, SIG_IGN);

  mistral::common::process_manager pm;
  auto& mgr = mistral::mcp::mcp_manager::instance();
  mgr.set_process_manager(&pm);

  stub_server s1, s2, s3;
  nlohmann::ordered_json out;
  std::string err;

  dripcore::scheduler scheduler;
  scheduler.spawn<preflight_scenario_task>(mgr, pm, s1, s2, s3, out, err);
  scheduler.run();

  // Detach before the stack process_manager goes away.
  mgr.set_process_manager(nullptr);
  mgr.configure({});

  REQUIRE(err.empty());
  // The MCP handshake itself fails (the stdio "server" is `true`), but
  // the preflight ran and reports the tracked session.
  CHECK(out["r1"].value("connected", true) == false);
  CHECK(out["r1"].value("process_session", "") == "sb-test");
  CHECK(out.value("pid1", -1) > 0);
  CHECK(out.value("count1", 0) == 1);
  CHECK(out["list1"]["id"] == "sb-test");
  CHECK(out["list1"]["running"] == true);
  CHECK(out["list1"]["command"] == "sleep");
  // Reused the running session: same pid, still one session.
  CHECK(out.value("pid2", -1) == out.value("pid1", -1));
  CHECK(out.value("count2", 0) == 1);
  // Exited session was replaced: new pid, still one session.
  CHECK(out.value("pid3", -1) > 0);
  CHECK(out.value("pid3", -1) != out.value("pid1", -1));
  CHECK(out.value("count3", 0) == 1);
}
