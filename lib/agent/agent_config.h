#ifndef MISTRAL_AGENT_CONFIG_H
#define MISTRAL_AGENT_CONFIG_H

#include "api/agent_api.h"
#include "api/chat_types.h"
#ifdef MISTRAL_ENABLE_TREE_SITTER
#include "tools/code_index.h"
#endif

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mistral::agent
{

  // ---- Model Configuration ----
  // Represents a model configuration for a specific provider.
  struct model_config
  {
    std::string provider; // "mistral", "openai", etc.

    // Provider-specific model identifiers. mistral-cli.json accepts a
    // single string or an array: an array makes every id selectable
    // mid-session via /model, so one agent entry can serve several models
    // of the same provider without duplicating the agent. The first id is
    // the default; agent_system tracks the active selection.
    std::vector<std::string> model_ids;

    // Capability flags. "capabilities" on the entry applies to every id in
    // model_ids; "model_capabilities" overrides individual ids (one entry's
    // id list can mix families, e.g. vision and non-vision models).
    std::optional<std::vector<std::string>> capabilities;
    std::map<std::string, std::vector<std::string>> model_capabilities;

    std::string api_key_env;        // Environment variable for API key
    std::string base_url;           // API base URL
    std::string api_version = "v1"; // API version

    // Sampling parameters (defaults)
    api::sampling_params sampling;

    // Strict tool schema mode (OpenAI-style). Client-side option controlling
    // tool schema generation only; not part of the API sampling parameters.
    std::optional<bool> strict_mode;
  };

  // Vision support of a model id, resolved from config plus a built-in
  // heuristic. Unknown means "not configured": callers treat it as
  // permissive (send the image, let the server error surface), while
  // known-unsupported means refuse (do not send).
  enum class vision_support
  {
    supported,
    unsupported,
    unknown
  };

  // Mistral's documented vision families: pixtral*, mistral-large*,
  // mistral-medium*, mistral-small*, ministral*. Used as the heuristic for
  // the "mistral" provider when no capabilities are configured.
  inline bool mistral_id_looks_vision(const std::string& model_id)
  {
    for (const char* prefix : {"pixtral", "mistral-large", "mistral-medium", "mistral-small", "ministral"})
    {
      const std::string_view p(prefix);
      if (model_id.size() >= p.size() && model_id.compare(0, p.size(), p) == 0)
        return true;
    }
    return false;
  }

  // Resolve vision support for one model id of a model entry: explicit
  // per-id capabilities win, then entry-level capabilities, then the
  // mistral-provider heuristic, then unknown.
  inline vision_support classify_model_vision(const model_config& cfg, const std::string& model_id)
  {
    auto it = cfg.model_capabilities.find(model_id);
    if (it != cfg.model_capabilities.end())
    {
      return std::find(it->second.begin(), it->second.end(), "vision") != it->second.end()
               ? vision_support::supported
               : vision_support::unsupported;
    }
    if (cfg.capabilities)
    {
      return std::find(cfg.capabilities->begin(), cfg.capabilities->end(), "vision") != cfg.capabilities->end()
               ? vision_support::supported
               : vision_support::unsupported;
    }
    if (cfg.provider == "mistral")
    {
      return mistral_id_looks_vision(model_id) ? vision_support::supported : vision_support::unknown;
    }
    return vision_support::unknown;
  }

  // ---- Server-side Agent Configuration ----
  // Describes a Mistral Agents API entity (POST /v1/agents). When set on
  // an agent, its task talks to the Conversations API (POST
  // /v1/conversations) with the server-side agent_id instead of POST
  // /v1/chat/completions. The server-side agent owns the model,
  // instructions and builtin tools (e.g. web_search), which execute
  // server-side.
  struct server_agent_config
  {
    std::string name;         // Server-side agent name (required)
    std::string instructions; // Agent instructions (supports file://)
    std::string description;
    std::vector<api::builtin_tool> tools; // Builtin tools, e.g. web_search
    // CompletionArgs (temperature, top_p, random_seed, ...) applied at
    // creation time. AgentsCompletionRequest does not accept
    // temperature/top_p/seed per request.
    std::optional<api::json> completion_args;
  };

  // Metadata key under which the server-side agent's config fingerprint
  // is stored (see server_agent_config_fingerprint).
  inline constexpr std::string_view server_agent_config_hash_key = "mistral-cli-config-hash";

  // Fingerprint of a server_agent config (model, tools, resolved
  // instructions, description, completion_args) as a hex string. Stored
  // in the server-side agent's metadata so that config drift is detected
  // when an existing agent is reused by name. The model is the resolved
  // model id sent in CreateAgentRequest.model.
  std::string server_agent_config_fingerprint(
    const server_agent_config& cfg,
    const std::string& resolved_instructions,
    const std::string& model
  );

  // ---- Agent Configuration ----
  // Represents an agent configuration that references a model by name.
  struct agent_config
  {
    std::string model; // Name of model from models section

    // Pinned model id within that entry (see model_config::model_ids).
    // When set, the agent always uses this id: /model (which sets the
    // entry's shared active selection) applies only to agents that do not
    // pin one. Lets several agents share one model entry while running on
    // different ids — e.g. a cheap researcher and a large main agent.
    // Validated against the entry's ids at load time.
    std::optional<std::string> model_id;

    std::string system_prompt;
    std::string tool_policy; // Can be: "deny", "allow", "require_approval", a JSON object as string, or
                             // "file://path/to/policy.json"
    std::vector<std::string> available_tools;

    // Server-side agent entity (Mistral Agents API). When set, the agent
    // task uses the Conversations API (POST /v1/conversations) instead
    // of POST /v1/chat/completions.
    std::optional<server_agent_config> server_agent;

    // Maps a tool name to a subagent (local agent id). Tool calls with
    // these names are routed to the named agent's subagent task instead
    // of being dispatched to the local tool registry.
    std::map<std::string, std::string> subagent_tools;

    // Sampling parameters (overrides model defaults)
    api::sampling_params sampling;

    // Strict tool schema mode override (see tool_schema_options)
    std::optional<bool> strict_mode;
  };

  // ---- Tool Schema Options ----
  // Client-side options controlling tool schema generation.
  // These are NOT API request parameters and are never serialized
  // into request bodies.
  struct tool_schema_options
  {
    bool strict_mode = false; // OpenAI-style strict tool schema mode
  };

  // ---- MCP Server Configuration ----
  // Describes one MCP server. Two transports are supported:
  //
  //   HTTP (Streamable HTTP):
  //     { "url": "http://127.0.0.1:6006/mcp" }
  //
  //   stdio (spawn a child process, JSON-RPC over pipes):
  //     { "command": "xerj", "args": ["mcp"],
  //       "env": { "XERJ_URL": "http://localhost:9200" } }
  //
  // An optional preflight section ensures a dependency is running
  // before the MCP server is connected:
  //
  //   "preflight": {
  //     "check_url": "http://localhost:9200",
  //     "start_command": ["xerj", "--insecure", "--data-dir", "~/xerj-data"],
  //     "post_start_command": ["xerj", "autoindex", "."]
  //   }
  //
  // Preflight flow: HTTP GET check_url; if it fails, spawn
  // start_command, poll check_url until it responds (or timeout),
  // then run post_start_command. Without "process_name" the process
  // is spawned detached (invisible to the process_* tools); with it,
  // the process runs as a tracked process_manager session under that
  // id (visible to process_list/process_read/process_kill, killed on
  // shutdown). "cwd" is the optional working directory of
  // start_command. Typical use is an HTTP server backed by a local
  // dev server:
  //
  //   { "url": "http://127.0.0.1:6006/mcp",
  //     "preflight": {
  //       "check_url": "http://127.0.0.1:6006",
  //       "start_command": ["npm", "run", "storybook"],
  //       "cwd": "examples/vue-storybook",
  //       "process_name": "storybook"
  //     } }
  //
  // An entry with "enabled": false is dropped when the config is loaded,
  // equivalent to the entry not being present (no auto-connect, not
  // listed by /mcp, template feature flags like xerj_enabled stay false).
  //
  // An https entry verifies the server certificate by default; a
  // self-signed dev endpoint can opt out with "verify_tls": false (see
  // the field comment below).
  struct mcp_server_config
  {
    // HTTP transport (Streamable HTTP endpoint).
    std::string url;

    // stdio transport (spawn a child process).
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;

    // Preflight: ensure a dependency is running before connecting.
    std::string check_url;
    std::vector<std::string> start_command;
    std::vector<std::string> post_start_command;
    // When non-empty, start_command runs as a tracked process_manager
    // session under this id instead of detached: visible to
    // process_list/process_read/process_kill, killed on shutdown. A
    // session with this id that is already running is reused, not
    // duplicated. Requires check_url.
    std::string process_name;
    // Optional working directory for start_command (e.g. the
    // storybook project dir); empty = inherit the CLI's cwd.
    std::string start_cwd;

    // Auto-connect on startup (default false). When true, the MCP
    // manager connects this server automatically when the scheduler
    // starts, without requiring /mcp connect.
    bool auto_connect = false;

    // Verify the server's TLS certificate for https endpoints: chain
    // against the system trust store plus the host identity (DNS name or
    // IP SAN). Default true. Set false only for a server whose
    // certificate cannot be validated — a self-signed dev endpoint —
    // because it disables authentication of the peer: anyone able to
    // intercept the connection can read the requests and forge the tool
    // results. A private CA is better handled with SSL_CERT_FILE /
    // SSL_CERT_DIR. The manager reports a warning while it is off.
    bool verify_tls = true;

    bool is_stdio() const
    {
      return !command.empty();
    }
  };

  // ---- File Read Guard ----
  // Caps how much of one file a single read tool call may return, so an
  // agent cannot fill the context window by reading a huge file whole
  // (third_party/nlohmann/json.hpp is ~25k lines).
  struct file_read_config
  {
    // Maximum number of lines a single read may return. A whole-file read
    // of a longer file is refused; a range read is truncated. 0 disables
    // the line limit.
    int max_lines = 1000;

    // Maximum number of source bytes a single read may return, including
    // original line endings but excluding line-number prefixes and other
    // rendering overhead. The line limit alone does not bound context: a
    // minified file has few lines and megabytes of text. 0 disables the
    // byte limit.
    int max_bytes = 64 * 1024;

    // External command that summarises a file's structure, returned
    // instead of the content when a whole-file read is refused, e.g.
    //   ["ast-outline", "outline", "{path}"]
    // "{path}" in any argument is replaced by the file path; when no
    // argument contains it, the path is appended. Empty = no hook: a
    // refused read reports the chunked-read hint alone. A command that
    // cannot be resolved at startup is ignored, so the guard never
    // depends on an external tool being installed.
    std::vector<std::string> outline_command;

    // Wall-clock timeout for outline_command, in seconds.
    int outline_timeout_seconds = 10;
  };

  // ---- Full Configuration ----
  // Represents the complete configuration loaded from mistral-cli.json.
  struct full_config
  {
    std::map<std::string, model_config> models;
    std::map<std::string, agent_config> agents;
#ifdef MISTRAL_ENABLE_TREE_SITTER
    tools::code_index_settings code_index;
#endif
    std::string default_policy = "deny";
    std::map<std::string, mcp_server_config> mcp_servers;
    file_read_config file_read;
  };

} // namespace mistral::agent

#endif // MISTRAL_AGENT_CONFIG_H
