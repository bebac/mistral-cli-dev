#ifndef MISTRAL_MCP_MANAGER_H
#define MISTRAL_MCP_MANAGER_H

#include "agent/agent_config.h"
#include "common/process_manager.h"
#include "mcp/mcp_client_interface.h"

#include <dripcore/awaitable.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mistral::mcp
{
  // Manages configured MCP servers: connecting them (MCP handshake),
  // registering their tools into the agent system's global tool
  // registry, and exposing status for the /mcp slash command.
  //
  // Servers are configured in mistral-cli.json. Two transports:
  //
  //   HTTP (Streamable HTTP):
  //     "mcpServers": {
  //       "storybook": { "url": "http://127.0.0.1:6006/mcp" }
  //     }
  //
  //   stdio (spawn a child process, JSON-RPC over pipes):
  //     "mcpServers": {
  //       "xerj": {
  //         "command": "xerj",
  //         "args": ["mcp"],
  //         "env": { "XERJ_URL": "http://localhost:9200" },
  //         "preflight": {
  //           "check_url": "http://localhost:9200",
  //           "start_command": ["xerj", "--insecure",
  //                             "--data-dir", "~/xerj-data"],
  //           "post_start_command": ["xerj", "autoindex", "."]
  //         }
  //       }
  //     }
  //
  // An HTTP server whose dependency is a local dev server can add
  // "process_name" (and optional "cwd") to the preflight: start_command
  // then runs as a tracked process_manager session under that id
  // (process_list / process_read / process_kill can see it, killed on
  // shutdown) instead of detached:
  //
  //     "mcpServers": {
  //       "storybook": {
  //         "url": "http://127.0.0.1:6006/mcp",
  //         "preflight": {
  //           "check_url": "http://127.0.0.1:6006",
  //           "start_command": ["npm", "run", "storybook"],
  //           "cwd": "examples/vue-storybook",
  //           "process_name": "storybook"
  //         }
  //       }
  //     }
  //
  // An entry with "enabled": false is dropped when the config is loaded —
  // equivalent to the entry not being present (no auto-connect, not
  // listed by /mcp, template feature flags like xerj_enabled stay false).
  //
  // Agents opt in to MCP tools via available_tools entries:
  //   "mcp:*"           - all tools from all connected servers
  //   "mcp:storybook"   - all tools from one server
  //   "stories-preview" - a single tool by registered name
  class mcp_manager
  {
  public:
    static mcp_manager& instance();

    // Configure from the "mcpServers" config section.
    // Replaces any previous configuration.
    void configure(const std::map<std::string, agent::mcp_server_config>& servers);

    // Wire the agent's process manager so a preflight start_command
    // with mcp_server_config::process_name can run as a tracked
    // session. Called once by agent_system after the manager is
    // created; nullptr restores detached spawning.
    void set_process_manager(common::process_manager* pm)
    {
      process_manager_ = pm;
    }

    // Connect one configured server: run preflight (if any), MCP
    // initialize handshake, tools/list, register tools into the
    // global tool registry. Returns a summary json.
    // Must run in dripcore task context.
    dripcore::awaitable<json> connect(const std::string& name);

    // Connect all configured servers. Returns an array of summaries.
    dripcore::awaitable<json> connect_all();

    // Connect all servers marked auto_connect=true. Returns an array
    // of summaries (same shape as connect_all).
    dripcore::awaitable<json> connect_auto();

    // Names of servers with auto_connect=true (for display).
    std::vector<std::string> auto_connect_servers() const;

    // Names of all configured servers, in configuration order. The list is
    // fixed by configure() (called once at startup, before the UI threads
    // exist), so it is safe to read from any thread.
    std::vector<std::string> server_names() const;

    // True once connect_auto() has completed at least once. Published in
    // the ui_status snapshot so a frontend can tell "still connecting"
    // from "connected nothing".
    bool auto_connect_finished() const
    {
      return auto_connect_finished_;
    }

    // True if all auto-connect servers are connected.
    bool auto_connect_all_connected() const;

    // Close all connected clients (kill stdio child processes).
    // Called during TUI shutdown so child processes are reaped
    // before process exit, not from static destructors.
    void shutdown();

    // Status of all configured servers (for /mcp).
    json status() const;

    // Tool names for an available_tools entry suffix: "*" or "" for
    // all connected servers, otherwise the tools of one server.
    std::vector<std::string> tool_names(const std::string& server) const;

    // Combined agent instructions from connected servers (from the
    // initialize result). Empty when nothing is connected.
    const std::string& instructions() const
    {
      return instructions_;
    }

    // Bumped whenever tools are registered; agent tasks compare it
    // against their snapshot to detect registry refreshes.
    uint64_t registry_version() const
    {
      return registry_version_;
    }

  private:
    mcp_manager() = default;

    struct server_state
    {
      agent::mcp_server_config config;
      std::shared_ptr<mcp_client_interface> client;
      bool connected = false;
      std::vector<std::string> tool_names;
      std::string instructions;
      std::string error;
      // Non-fatal preflight problem (e.g. post_start_command exited
      // non-zero). The server may still be connected.
      std::string warning;
    };

    // Run the preflight for one server: check_url, start_command,
    // post_start_command. Returns an error string or empty on success.
    // A non-fatal post_start_command failure is written to *warning
    // (when non-null) instead of failing the connect.
    dripcore::awaitable<std::string> run_preflight(const agent::mcp_server_config& cfg, std::string* warning = nullptr);

    // Run post_start_command (if configured) and record a non-fatal
    // warning (exit code + captured output tail) on failure.
    dripcore::awaitable<void> run_post_start(const agent::mcp_server_config& cfg, std::string* warning);

    // HTTP GET to check if a URL is reachable. Returns true on 2xx.
    dripcore::awaitable<bool> http_check(const std::string& url);

    // Start cfg.start_command as a tracked process_manager session
    // named cfg.process_name: reuses a running session with that id
    // (e.g. the agent started it via process_start), replaces an
    // exited one. Requires process_manager_ != nullptr.
    common::process_start_result start_tracked(const agent::mcp_server_config& cfg);

    // Spawn a detached process (start_command). Returns the pid or -1.
    pid_t spawn_detached(const std::vector<std::string>& command);

    // Run a command and wait for it to complete (post_start_command).
    // When captured_output is non-null it receives the tail of the
    // child's stdout+stderr (capped — the error message is at the end).
    dripcore::awaitable<int> run_command(const std::vector<std::string>& command, std::string* captured_output = nullptr);

    void rebuild_instructions();

    std::map<std::string, server_state> servers_;
    // Snapshot of the configured server names, written by configure() only.
    std::vector<std::string> configured_names_;
    std::string instructions_;
    uint64_t registry_version_ = 0;
    bool auto_connect_finished_ = false;
    // Set by agent_system; when null, preflight start_command falls
    // back to spawn_detached().
    common::process_manager* process_manager_ = nullptr;
  };

} // namespace mistral::mcp

#endif // MISTRAL_MCP_MANAGER_H
