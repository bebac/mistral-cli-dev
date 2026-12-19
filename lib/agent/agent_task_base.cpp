#include "agent/agent_task_base.h"

#include "common/string_utils.h"
#include "mcp/mcp_manager.h"
#include "tools/exec_tools.h"
#include "tools/process_tools.h"
#include "trace/trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>

namespace mistral::agent
{
  agent_task_base::agent_task_base(
    const std::string& agent_id,
    std::shared_ptr<dripcore::channel<std::string>> input_ch,
    std::shared_ptr<dripcore::channel<std::string>> output_ch,
    std::shared_ptr<dripcore::channel<prompt_message>> prompt_ch
  )
    : agent_id_(agent_id), input_ch_(std::move(input_ch)), output_ch_(std::move(output_ch)),
      prompt_ch_(std::move(prompt_ch)), chat_(), session_id_(mistral::utils::generate_session_id())
  {
    // Load configuration from agent_system
    const auto& agent_cfg = agent_system::instance().get_agent_config(agent_id_);
    const auto& model_cfg = agent_system::instance().get_model_config(agent_cfg.model);

    // Set model, api_version, provider, and system prompt
    model_ = agent_system::instance().resolve_model_id(agent_cfg);
    api_version_ = model_cfg.api_version;
    provider_ = api::provider_registry::create(model_cfg.provider);
    system_prompt_ = agent_system::instance().resolve_system_prompt(agent_cfg, model_);

    // Resolve sampling parameters (model defaults + agent overrides)
    sampling_params_ = agent_system::instance().resolve_sampling_params(agent_cfg);

    // Create tool registry with filtered tools
    tools_ = agent_system::instance().create_tool_registry(agent_cfg.available_tools);

    // Remember the MCP registry version to detect later registrations
    // (see refresh_mcp_tools).
    mcp_registry_version_ = mcp::mcp_manager::instance().registry_version();

    // Apply tool schema options (client-side, not part of the API request)
    auto schema_opts = agent_system::instance().resolve_tool_schema_options(agent_cfg);
    tools_.set_strict_mode(schema_opts.strict_mode);

    // Set up policy engine from resolved tool policy
    auto tool_policy_config = agent_system::instance().resolve_tool_policy(agent_cfg);
    policy_engine_.load_configuration(tool_policy_config);

    // Get the request channel for this agent's transport endpoint
    request_ch_ = agent_system::instance().request_ch_for(agent_id_);

    // Get stats channel
    stats_ch_ = agent_system::instance().stats_ch();

    // Create response channel for this agent
    response_ch_ = std::make_shared<dripcore::channel<api::api_event>>(32);

    // Set system message
    if (!system_prompt_.empty())
    {
      chat_.set_system_message(system_prompt_);
    }
  }

  std::string agent_task_base::chat_request_path() const
  {
    return "/" + api_version_ + "/chat/completions";
  }

  std::string agent_task_base::build_request_body(const api::json& tools_schema) const
  {
    return provider_->build_chat_request(model_, chat_.messages(), tools_schema, true, session_id_, sampling_params_);
  }

  bool agent_task_base::request_stream() const
  {
    return true;
  }

  api::stream_delta agent_task_base::parse_response_delta(const api::json& j) const
  {
    return provider_->parse_stream_delta(j);
  }

  void agent_task_base::refresh_mcp_tools()
  {
    auto& mgr = mcp::mcp_manager::instance();
    if (mgr.registry_version() == mcp_registry_version_)
    {
      return;
    }
    mcp_registry_version_ = mgr.registry_version();

    // Rebuild the filtered registry from the global one.
    const auto& agent_cfg = agent_system::instance().get_agent_config(agent_id_);
    tools_ = agent_system::instance().create_tool_registry(agent_cfg.available_tools);
    auto schema_opts = agent_system::instance().resolve_tool_schema_options(agent_cfg);
    tools_.set_strict_mode(schema_opts.strict_mode);

    // Surface the MCP servers' agent instructions to the model.
    apply_system_prompt();
  }

  void agent_task_base::apply_system_prompt()
  {
    std::string prompt = system_prompt_;
    const auto& instructions = mcp::mcp_manager::instance().instructions();
    if (!instructions.empty())
    {
      prompt += "\n\n# MCP server instructions\n\n" + instructions;
    }
    if (!prompt.empty())
    {
      chat_.set_system_message(prompt);
    }
  }

  auto agent_task_base::agent_loop() -> dripcore::awaitable<void>
  {
    // Pick up MCP tools registered after construction (e.g. via /mcp
    // connect) before building the schema for this request.
    refresh_mcp_tools();

    auto tools_schema = tools_.get_schema();
    bool final_answer = false;
    int retry_count = 0;

    while (!final_answer)
    {
      // If the input channel has been closed (shutdown), don't start
      // a new API request — exit the loop so teardown can proceed.
      if (input_ch_ && input_ch_->is_closed())
      {
        break;
      }

      // Create a fresh response channel for each request attempt.
      // This allows cancellation (closing the channel) without affecting
      // future requests, and ensures retries get a clean channel.
      response_ch_ = std::make_shared<dripcore::channel<api::api_event>>(32);

      // Build and send API request.
      auto body = build_request_body(tools_schema);

      agent_loop_on_sending_chat_request();

      // Register the response channel for cancellation support. The
      // channel is captured by value because a retry replaces
      // response_ch_ with a fresh one.
      agent_system::instance().set_current_cancel([ch = response_ch_]() { ch->close(); });

      // Build request with the endpoint path
      std::string path = chat_request_path();
      request_ch_->try_send(
        {.path = path, .body = std::move(body), .stream = request_stream(), .response_ch = response_ch_}
      );

      // Consume streaming events.
      std::vector<api::message_content> accumulated_content;
      std::vector<api::tool_call> accumulated_tool_calls;
      bool cancelled = false;
      bool retry = false;
      bool stream_error = false;
      std::string retry_error;
      std::string stream_error_msg;
      std::optional<api::api_event> retry_evt;

      while (true)
      {
        auto evt = co_await response_ch_->recv(this);

        if (!evt)
        {
          cancelled = true;
          final_answer = true;
          break;
        }
        if (evt->type == api::event_type::done)
        {
          // The request came through — reset the retry budget so a later,
          // unrelated failure gets the full retry count again.
          retry_count = 0;
          break;
        }
        if (evt->type == api::event_type::error)
        {
          if (retry_count < max_retries_for(*evt) && is_retryable_error(*evt))
          {
            retry_error = evt->payload;
            retry_evt = *evt;
            retry = true;
            break;
          }
          agent_loop_on_error(evt->payload);
          final_answer = true;
          break;
        }

        // Parse SSE data JSON.
        try
        {
          auto j = api::json::parse(evt->payload);

          if (j.contains("usage"))
          {
            if (stats_ch_)
            {
              stats_ch_->try_send({stat_id::api_usage, j.at("usage")});
            }
          }

          auto delta = parse_response_delta(j);

          // Handle content
          for (const auto& mc : delta.content)
          {
            agent_loop_on_message_content(mc);
            accumulate_message_content(accumulated_content, mc);
          }

          // Accumulate tool calls from deltas.
          if (delta.tool_calls)
          {
            for (auto& tc : *delta.tool_calls)
            {
              auto orphaned = accumulate_tool_call(accumulated_tool_calls, std::move(tc));
              if (orphaned)
              {
                // The server sent text as function.name on a subsequent
                // chunk — recover it as content so it isn't lost.
                std::cerr << std::format(
                  "[agent] warning: recovered orphaned function.name text ({} chars)\n", orphaned->size()
                );
                api::message_content mc{.type = "text", .content = std::move(*orphaned)};
                agent_loop_on_message_content(mc);
                accumulate_message_content(accumulated_content, std::move(mc));
              }
            }
          }

          // Check finish reason.
          if (delta.finish_reason == "tool_calls" || delta.finish_reason == "stop")
          {
            // Will be handled after breaking out of the event loop.
          }
          else if (delta.finish_reason == "error")
          {
            // The server aborted generation mid-stream. The chunk may
            // carry a choices[0].error object with the reason — surface
            // it instead of a bare "got finish_reason 'error'", and keep
            // the raw chunk in the trace log for diagnosis. This ends
            // the turn: the stream is finished, so there is nothing more
            // to consume.
            trace::logger::instance().trace(
              trace::category::parse, "stream finish_reason 'error' chunk: {}", evt->payload
            );
            stream_error = true;
            stream_error_msg = finish_reason_error_message(evt->payload, delta.error);
            // Retry only when nothing was streamed yet: partial content
            // has already been rendered, so re-sending the request would
            // duplicate it in the UI.
            if (accumulated_content.empty() && accumulated_tool_calls.empty())
            {
              retry_evt = api::api_event{api::event_type::error, stream_error_msg};
              if (retry_count < max_retries_for(*retry_evt))
              {
                retry_error = stream_error_msg;
                retry = true;
              }
            }
            break;
          }
          else if (!delta.finish_reason.empty())
          {
            std::cerr << "[agent] unexpected finish reason '" << delta.finish_reason << "'" << std::endl;
          }
        }
        catch (const std::exception& e)
        {
          agent_loop_on_error(std::format("malformed SSE data '{}' {}", evt->payload, e.what()));
        }
      }

      // Unregister the cancel hook — request is no longer in flight.
      agent_system::instance().clear_current_cancel();

      if (retry)
      {
        retry_count++;
        if (in_thinking_)
          thinking_end();
        auto delay = retry_delay_for(*retry_evt, retry_count);
        agent_loop_on_error(
          std::format(
            "Retrying ({}/{}) after {}s: {}", retry_count, max_retries_for(*retry_evt), delay.count(), retry_error
          )
        );
        co_await sleep_for(delay);
        continue;
      }

      if (cancelled)
      {
        agent_loop_on_cancelled();
      }
      else if (stream_error)
      {
        // finish_reason 'error': report the detailed error and end the
        // turn. Keep any partial content in the history (it was already
        // rendered), but don't execute tool calls or treat this as a
        // normal final answer.
        agent_loop_on_error(stream_error_msg);
        if (!accumulated_content.empty())
        {
          chat_.add_assistant_message(accumulated_content);
        }
        agent_loop_on_completed(accumulated_content);
        final_answer = true;
      }
      else if (!accumulated_tool_calls.empty())
      {
        // PARSE AND STORE PATCHSET FROM accumulated_content BEFORE tool execution
        if (!try_parse_and_store_patchset(accumulated_content))
        {
          // No patchset ID marker found — try to parse edit blocks and
          // append to an ongoing patchset (supports interleaved tool calls).
          try_parse_and_append_edits(accumulated_content);
        }

        // Close any open thinking block before emitting tool call output.
        // If the model goes directly from thinking to tool calls (no text
        // in between), thinking_end() would never be called, leaving
        // in_thinking_ true and missing the newline separator.
        if (in_thinking_)
          thinking_end();

        // Sanitize tool call arguments for storage. The assistant message
        // is sent back in the conversation history on subsequent API requests.
        // If function.arguments contains invalid JSON, OpenAI-compatible
        // providers (e.g. GreenPT) reject the entire request, causing the
        // agent to silently fail on all future messages. Replace invalid
        // JSON with an empty object so the stored message is always valid.
        auto stored_tool_calls = accumulated_tool_calls;
        for (auto& tc : stored_tool_calls)
        {
          try
          {
            [[maybe_unused]] auto res = api::json::parse(tc.function.arguments);
          }
          catch (...)
          {
            tc.function.arguments = "{}";
          }
        }

        for (auto& tc : stored_tool_calls)
        {
          if (!tc.function.name.empty() && !tools_.has_tool(tc.function.name))
          {
            std::cerr << std::format(
              "[agent] warning: unknown tool '{}' (length {})\n",
              tc.function.name.substr(0, 80),
              tc.function.name.size()
            );
            if (tc.function.name.size() > 80)
            {
              tc.function.name = tc.function.name.substr(0, 77) + "...";
            }
          }
        }

        // Add assistant message with accumulated content and tool calls.
        chat_.add_assistant_message(std::move(accumulated_content), std::move(stored_tool_calls));

        // Execute each tool call.
        for (const auto& tc : accumulated_tool_calls)
        {
          co_await agent_loop_do_tool_call(tc);
        }
      }
      else
      {
        // Final text response.
        if (!accumulated_content.empty())
        {
          // PARSE AND STORE PATCHSET FROM accumulated_content
          if (!try_parse_and_store_patchset(accumulated_content))
          {
            // No patchset ID marker found — try to parse edit blocks and
            // append to an ongoing patchset (supports interleaved tool calls).
            try_parse_and_append_edits(accumulated_content);
          }

          chat_.add_assistant_message(std::move(accumulated_content));
        }
        agent_loop_on_completed(accumulated_content);
        final_answer = true;
      }
    }
    co_return;
  }

  void agent_task_base::agent_loop_on_completed(std::vector<api::message_content>& accumulated_content)
  {
    if (output_ch_)
    {
      std::string final_answer;
      for (const auto& mc : accumulated_content)
      {
        if (mc.type == "text")
        {
          final_answer += mc.content;
        }
      }
      output_ch_->try_send(final_answer);
    }
  }

  // Helper methods
  std::optional<std::pair<std::string, std::vector<tools::file_edit_t>>> agent_task_base::try_parse_and_store_patchset(
    const std::vector<api::message_content>& accumulated_content
  )
  {
    auto accumulated_text = accumulate_text(accumulated_content);
    auto parse_result = tools::parse_edits_with_patchset(accumulated_text);
    if (parse_result)
    {
      auto& sys = agent_system::instance();
      // If a non-applied patchset with the same ID already exists, append
      // to it instead of overwriting. This supports interleaved tool calls
      // during patchset emission.
      auto existing = sys.get_patchset(parse_result->first);
      if (existing && !existing->applied)
      {
        sys.append_edits(parse_result->first, parse_result->second);
        // Return the full merged edit list
        auto merged = sys.get_patchset(parse_result->first);
        if (merged)
        {
          return std::make_pair(merged->patchset_id, merged->edits);
        }
      }
      else
      {
        sys.store_patchset(parse_result->first, parse_result->second);
      }
    }
    return parse_result;
  }

  std::optional<std::pair<std::string, std::vector<tools::file_edit_t>>> agent_task_base::try_parse_and_append_edits(
    const std::vector<api::message_content>& accumulated_content
  )
  {
    auto accumulated_text = accumulate_text(accumulated_content);

    // Try to parse edit blocks without requiring a patchset ID marker
    auto edits = tools::parse_edit_blocks(accumulated_text);
    if (!edits)
    {
      return std::nullopt;
    }

    // Only append if there's an ongoing non-applied patchset
    auto& sys = agent_system::instance();
    auto current_id = sys.get_current_patchset_id();
    if (!current_id)
    {
      return std::nullopt;
    }

    auto existing = sys.get_patchset(*current_id);
    if (!existing || existing->applied)
    {
      return std::nullopt;
    }

    sys.append_edits(*current_id, *edits);

    // Return the full merged edit list
    auto merged = sys.get_patchset(*current_id);
    if (merged)
    {
      return std::make_pair(merged->patchset_id, merged->edits);
    }
    return std::nullopt;
  }

  void agent_task_base::accumulate_message_content(
    std::vector<api::message_content>& accumulated,
    api::message_content mc
  )
  {
    for (auto& acc_mc : accumulated)
    {
      if (acc_mc.type == mc.type)
      {
        acc_mc.content += mc.content;
        if (mc.closed)
        {
          acc_mc.closed = mc.closed;
        }
        return;
      }
    }
    accumulated.push_back(std::move(mc));
  }

  std::optional<std::string> agent_task_base::accumulate_tool_call(
    std::vector<api::tool_call>& accumulated,
    api::tool_call tc
  )
  {
    if (!tc.id.empty())
    {
      // First chunk of a new tool call (has id, possibly name).
      accumulated.push_back(std::move(tc));
      return std::nullopt;
    }

    std::optional<std::string> orphaned_name;

    if (tc.index.has_value())
    {
      // OpenAI-compatible streaming: use index to find the matching
      // tool call, even if chunks from different calls are interleaved.
      auto it = std::find_if(accumulated.begin(), accumulated.end(), [&](const api::tool_call& c) {
        return c.index == tc.index;
      });
      if (it != accumulated.end())
      {
        // Per the OpenAI streaming spec, function.name is sent only in
        // the first chunk (with id). Only set if not already present,
        // to prevent contamination from malformed server responses
        // where text content bleeds into the function.name field.
        if (it->function.name.empty() && !tc.function.name.empty())
        {
          it->function.name = tc.function.name;
        }
        else if (!tc.function.name.empty())
        {
          // Name already set but server sent another name fragment —
          // this is malformed. Recover the text as content.
          orphaned_name = std::move(tc.function.name);
        }
        it->function.arguments += tc.function.arguments;
      }
    }
    else if (!accumulated.empty())
    {
      // Fallback: append to last (Mistral format, no index field).
      auto& last = accumulated.back();
      if (last.function.name.empty() && !tc.function.name.empty())
      {
        last.function.name = tc.function.name;
      }
      else if (!tc.function.name.empty())
      {
        orphaned_name = std::move(tc.function.name);
      }
      last.function.arguments += tc.function.arguments;
    }

    return orphaned_name;
  }

  namespace
  {
    // Split a tool's JSON result into the text part and image blocks. The
    // reserved "images" array ([{"mimeType","data"}]) becomes image_url
    // blocks and is removed from the text result.
    tool_execution_result make_tool_result(api::json result)
    {
      tool_execution_result out;
      if (result.is_object() && result.contains("images") && result["images"].is_array())
      {
        for (const auto& img : result["images"])
        {
          if (img.is_object() && img.contains("mimeType") && img["mimeType"].is_string() && img.contains("data") &&
              img["data"].is_string())
          {
            api::message_content mc;
            mc.type = "image_url";
            mc.image_url =
              "data:" + img["mimeType"].get<std::string>() + ";base64," + img["data"].get<std::string>();
            out.images.push_back(std::move(mc));
          }
        }
        result.erase("images");
      }
      out.text = result.is_string() ? result.get<std::string>() : result.dump();
      return out;
    }
  } // namespace

  auto agent_task_base::execute_tool(const api::tool_call& tc) -> dripcore::awaitable<tool_execution_result>
  {
    // Route subagent-backed tools to the configured subagent. The tool
    // schema is registered locally (so the model can call it), but
    // execution is delegated to another agent's subagent task.
    const auto& agent_cfg = agent_system::instance().get_agent_config(agent_id_);
    if (auto it = agent_cfg.subagent_tools.find(tc.function.name); it != agent_cfg.subagent_tools.end())
    {
      // The subagent prompt is the tool's "query" argument when present,
      // otherwise the raw JSON arguments.
      std::string prompt = tc.function.arguments;
      try
      {
        auto args = api::json::parse(tc.function.arguments);
        if (args.contains("query") && args["query"].is_string())
        {
          prompt = args["query"].get<std::string>();
        }
      }
      catch (...)
      {
        // Malformed arguments are passed through as-is.
      }
      co_return tool_execution_result{.text = co_await agent_system::instance().run_subagent(*this, it->second, prompt)};
    }

    // exec is the one tool whose progress is worth showing while it runs,
    // so it is driven here rather than through tools_.dispatch: this
    // coroutine is the only place holding both the event loop and the
    // render sink (via on_tool_output). has_tool() keeps the agent's
    // available_tools filter authoritative; malformed arguments fall
    // through to the dispatcher so its error reporting is unchanged.
    if (tc.function.name == "exec" && tools_.has_tool("exec"))
    {
      api::json tool_args;
      try
      {
        tool_args = api::json::parse(tc.function.arguments);
      }
      catch (const std::exception&)
      {
        // Reported by the dispatcher below.
      }
      if (auto exec_request = tools::exec_tools::parse_request(tool_args))
      {
        co_return tool_execution_result{.text = co_await run_exec_tool(*exec_request)};
      }
    }

    // Build the request before the co_await expression: constructing a
    // nested braced temporary inside the co_await triggers a GCC 13
    // internal compiler error (build_special_member_call ICE).
    api::json request{{"function", {{"name", tc.function.name}, {"arguments", tc.function.arguments}}}};
    auto result = co_await tools_.dispatch(std::move(request));
    co_return make_tool_result(std::move(result));
  }

  auto agent_task_base::run_exec_tool(const tools::exec_request& request) -> dripcore::awaitable<std::string>
  {
    auto out_ch = std::make_shared<dripcore::channel<tools::exec_event>>(32);
    auto cancel_requested = std::make_shared<std::atomic<bool>>(false);

    spawn_local<tools::exec_run_task>(
      request.command, request.args, request.cwd, request.timeout_seconds, out_ch, cancel_requested
    );

    // ESC stops the command rather than the (not yet started) API
    // request. The flag is set instead of closing the channel, because a
    // closed channel could not carry the partial result back.
    agent_system::instance().set_current_cancel([flag = cancel_requested]() { flag->store(true); });

    std::string result;
    try
    {
      while (auto evt = co_await out_ch->recv(this))
      {
        if (evt->kind == tools::exec_event::type::output)
        {
          on_tool_output(evt->text);
        }
        else
        {
          result = std::move(evt->text);
        }
      }
    }
    catch (...)
    {
      // Cancelled or shutting down: tell the run task to stop the child,
      // drop the hook, and let the cancellation propagate.
      out_ch->close();
      agent_system::instance().clear_current_cancel();
      throw;
    }

    agent_system::instance().clear_current_cancel();

    if (result.empty())
    {
      // The channel closed without a result, which only happens when the
      // run task was torn down. Never hand the model an empty result.
      result = build_tool_rejection("error", "exec did not return a result").dump();
    }
    co_return result;
  }

  std::string agent_task_base::accumulate_text(const std::vector<api::message_content>& accumulated_content)
  {
    size_t total_size = 0;
    for (const auto& mc : accumulated_content)
    {
      if (mc.type == "text")
      {
        total_size += mc.content.size();
      }
    }
    std::string text;
    text.reserve(total_size);
    for (const auto& mc : accumulated_content)
    {
      if (mc.type == "text")
      {
        text += mc.content;
      }
    }
    return text;
  }

  policy_result agent_task_base::evaluate_tool_policy(const api::tool_call& tc, const api::json& tool_args) const
  {
    policy_context ctx{.tool_name = tc.function.name, .tool_arguments = tool_args, .working_directory = ""};

    // patchset_apply writes the files stored in the patchset, not a path
    // named in its arguments: feed the stored edit paths to the engine so
    // directory / path_prefix rules can scope the apply. The patchset is
    // stored before tool calls execute, so the list is complete here.
    if (tc.function.name == "patchset_apply" && tool_args.contains("patchset_id") &&
        tool_args["patchset_id"].is_string())
    {
      if (auto patchset = agent_system::instance().get_patchset(tool_args["patchset_id"].get<std::string>()))
      {
        for (const auto& edit : patchset->edits)
        {
          ctx.tool_paths.push_back(edit.file_path);
        }
      }
    }

    return policy_engine_.evaluate(ctx);
  }

  std::optional<std::string> agent_task_base::precheck_tool_call(
    const api::tool_call& tc,
    const api::json& tool_args
  ) const
  {
    // exec and process_start share the command/args/cwd shape, so both
    // get the same fail-fast validation (no shell syntax, command and
    // cwd must exist).
    if (tc.function.name != "exec" && tc.function.name != "process_start")
    {
      return std::nullopt;
    }

    // Malformed arguments are reported by the tool dispatcher.
    std::optional<mistral::tools::exec_request> request;
    if (tc.function.name == "exec")
    {
      request = mistral::tools::exec_tools::parse_request(tool_args);
    }
    else
    {
      request = mistral::tools::process_tools::parse_request(tool_args);
    }
    if (!request)
    {
      return std::nullopt;
    }

    return mistral::tools::exec_tools::validate(request->command, request->args, request->cwd);
  }

  api::json agent_task_base::build_tool_rejection(const std::string& status, const std::string& message)
  {
    return api::json{{"status", status}, {"message", message}};
  }

  auto agent_task_base::execute_and_record_tool(const api::tool_call& tc) -> dripcore::awaitable<tool_execution_result>
  {
    auto res = co_await execute_tool(tc);

    // Refuse images for a model known to lack vision: the image is not
    // attached; the tool result says so instead.
    if (!res.images.empty())
    {
      const auto& agent_cfg = agent_system::instance().get_agent_config(agent_id_);
      if (agent_system::instance().model_vision_support(agent_cfg.model) == vision_support::unsupported)
      {
        res.text += std::format(
          "\n[{} image(s) from tool '{}' not attached: model '{}' does not support images]",
          res.images.size(),
          tc.function.name,
          model_
        );
        res.images.clear();
      }
    }

    std::vector<api::message_content> blocks;
    if (!res.text.empty())
    {
      api::message_content text_mc;
      text_mc.type = "text";
      text_mc.content = res.text;
      blocks.push_back(std::move(text_mc));
    }

    for (const auto& img : res.images) {
      blocks.push_back(img);
    }

    chat_.add_tool_result(tc.function.name, tc.id, blocks);
    co_return res;
  }

  std::string agent_task_base::finish_reason_error_message(
    const std::string& raw_payload, const std::optional<std::string>& server_error
  )
  {
    std::string msg = "model stream ended with finish_reason 'error'";
    if (server_error && !server_error->empty())
    {
      msg += ": " + *server_error;
    }
    else
    {
      // No structured error in the chunk — include a truncated raw chunk
      // so the failure is still diagnosable from the UI/log.
      constexpr std::size_t k_max_chunk = 200;
      if (raw_payload.size() > k_max_chunk)
      {
        msg += " (chunk: " + raw_payload.substr(0, k_max_chunk) + "...)";
      }
      else
      {
        msg += " (chunk: " + raw_payload + ")";
      }
    }
    return msg;
  }

  bool agent_task_base::is_retryable_error(const api::api_event& evt)
  {
    // HTTP status code errors: use the structured http_status field when
    // available (set by the HTTP coordinator in stream_response_state::finalize).
    // Retry on 503 (service unavailable), 502 (bad gateway), 429 (rate limited).
    if (evt.http_status)
    {
      int status = *evt.http_status;
      return status == 503 || status == 502 || status == 429;
    }

    // Connection-level errors (server closed, network error, stream reset,
    // send failure — can happen if the server closes the connection between
    // the connected() check and the actual send). These don't have an HTTP
    // status code, so we match on the error message string.
    const auto& error = evt.payload;
    if (
      error.find("connection closed") != std::string::npos || error.find("connection error") != std::string::npos ||
      error.find("stream reset") != std::string::npos || error.find("send error") != std::string::npos
    )
    {
      return true;
    }
    return false;
  }

  int agent_task_base::max_retries_for(const api::api_event& evt)
  {
    // 429 (rate limited / backend out of capacity) is worth more patience
    // than a transient 5xx or a dropped connection.
    if (evt.http_status && *evt.http_status == 429)
    {
      return 5;
    }
    return 3;
  }

  std::chrono::seconds agent_task_base::retry_delay_for(const api::api_event& evt, int retry_count)
  {
    if (evt.http_status && *evt.http_status == 429)
    {
      // Rate limited: start at 5s, double per attempt, capped at 60s
      // (5s, 10s, 20s, 40s, 60s).
      int shift = std::min(retry_count - 1, 4);
      return std::chrono::seconds(std::min(5 << shift, 60));
    }
    // Transient errors: 1s, 2s, 4s.
    return std::chrono::seconds(1 << (retry_count - 1));
  }
} // namespace mistral::agent
