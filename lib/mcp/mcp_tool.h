#ifndef MISTRAL_MCP_TOOL_H
#define MISTRAL_MCP_TOOL_H

#include "agent/tool_registry.h"
#include "mcp/mcp_client_interface.h"
#include "mcp/strict_schema.h"

#include <cstddef>
#include <format>
#include <optional>
#include <string>

namespace mistral::mcp
{
  // Maximum size of an MCP tool result handed to the model. A server can
  // return an arbitrarily large payload (a broad grep, a whole document);
  // excess is dropped and flagged rather than passed on, mirroring exec's
  // stdout/stderr cap, so a single call cannot blow the context window.
  inline constexpr std::size_t k_max_result_bytes = 64 * 1024;

  // Image items in a tools/call result are passed through as blocks, not
  // text: at most k_max_images_per_result per result, and at most
  // k_max_image_data_bytes of base64 each (~14 MB covers a 10 MB image).
  // Excess images are dropped with a note in the text portion.
  inline constexpr std::size_t k_max_images_per_result = 4;
  inline constexpr std::size_t k_max_image_data_bytes = 14 * 1024 * 1024;

  // Move {"type":"image","data","mimeType"} items out of the result's
  // content[] array into a top-level "images" array of
  // {"mimeType","data"} objects, applying the per-result and per-image
  // caps. The agent layer turns "images" into image_url content blocks;
  // the remaining content[] stays text-shaped so the model sees the same
  // structure as before.
  inline json extract_image_items(json result)
  {
    if (!result.is_object() || !result.contains("content") || !result["content"].is_array())
    {
      return result;
    }
    json images = json::array();
    json text_items = json::array();
    std::size_t dropped = 0;
    for (auto& item : result["content"])
    {
      if (item.is_object() && item.value("type", "") == "image" && item.contains("data") && item["data"].is_string())
      {
        const auto& data = item["data"].get_ref<const std::string&>();
        if (images.size() < k_max_images_per_result && data.size() <= k_max_image_data_bytes)
        {
          images.push_back({{"mimeType", item.value("mimeType", "image/png")}, {"data", data}});
        }
        else
        {
          ++dropped;
        }
      }
      else
      {
        text_items.push_back(std::move(item));
      }
    }
    if (dropped > 0)
    {
      text_items.push_back(json{
        {"type", "text"},
        {"text", std::format("[{} image(s) from this tool result dropped: over the per-result image limit]", dropped)}
      });
    }
    result["content"] = std::move(text_items);
    if (!images.empty())
    {
      result["images"] = std::move(images);
    }
    return result;
  }

  // Cap the model-facing size of a tools/call result. The text portions are
  // capped at k_max_result_bytes; a top-level "images" array (if any) is
  // passed through untouched so base64 payloads are never truncated into
  // garbage. A result that fits is returned unchanged. A larger result
  // without images is truncated to k_max_result_bytes and returned as a
  // string whose tail names how much was dropped (legacy shape); with
  // images present, the truncated text is wrapped in a content[] text item
  // and the images are re-attached.
  inline json cap_result_size(json result)
  {
    json images = json::array();
    if (result.is_object() && result.contains("images"))
    {
      images = std::move(result["images"]);
      result.erase("images");
    }

    std::string serialized = result.dump();
    const std::size_t total = serialized.size();
    if (total <= k_max_result_bytes)
    {
      if (!images.empty())
      {
        result["images"] = std::move(images);
      }
      return result;
    }

    serialized.resize(k_max_result_bytes);
    serialized += "\n[... MCP tool result truncated: ";
    serialized += std::to_string(total - k_max_result_bytes);
    serialized += " of ";
    serialized += std::to_string(total);
    serialized += " bytes omitted ...]";

    if (images.empty())
    {
      return json(std::move(serialized));
    }
    json out = {{"content", json::array({json{{"type", "text"}, {"text", std::move(serialized)}}})}};
    out["images"] = std::move(images);
    return out;
  }

  // Dynamic tool_interface bridging a remote MCP tool into the agent
  // tool registry. The remote inputSchema is forwarded verbatim (MCP
  // schemas use draft-07 with anyOf unions that cannot be re-derived
  // from C++ types), and execute() forwards to tools/call.
  //
  // Works with any mcp_client_interface implementation (HTTP or stdio
  // transport).
  class mcp_tool : public agent::tool_interface
  {
  public:
    mcp_tool(std::shared_ptr<mcp_client_interface> client, std::string name, std::string description, json input_schema)
      : client_(std::move(client)), name_(std::move(name)), description_(std::move(description)),
        input_schema_(std::move(input_schema))
    {
      strict_schema_ = normalize_strict_schema(input_schema_);
    }

    dripcore::awaitable<json> execute(const json& args) override
    {
      // Returns the tools/call result object (content[] and, when
      // declared, structuredContent), with image content items moved to a
      // top-level "images" array and the text capped to k_max_result_bytes,
      // so a server cannot flood the context and base64 screenshots are
      // never truncated into text. Exceptions propagate to
      // tool_registry::dispatch, which converts them to error strings.
      //
      // In strict mode the model must send every property, using null
      // for unused optional ones; drop those nulls so the server sees
      // the same arguments as in non-strict mode.
      json call_args = strip_synthetic_nulls(args, input_schema_);
      json result = co_await client_->call_tool(name_, call_args);
      result = extract_image_items(std::move(result));
      co_return cap_result_size(std::move(result));
    }

    json get_schema(const std::string& tool_name, bool strict) override
    {
      // In strict mode the remote schema is normalized to strict form
      // (additionalProperties: false, every property required, optional
      // properties nullable, oneOf -> anyOf). Schemas that cannot be
      // normalized are passed through verbatim and stay non-strict;
      // supports_strict() reports that so the registry can keep the
      // whole request non-strict.
      const bool use_strict = strict && strict_schema_.has_value();
      json function = {
        {"name", tool_name},
        {"description", description_},
        {"parameters",
         use_strict ? *strict_schema_ : (input_schema_.is_object() ? input_schema_ : json::object())}
      };
      if (use_strict)
      {
        function["strict"] = true;
      }
      return {{"type", "function"}, {"function", function}};
    }

    // True when the remote schema can be normalized to strict form.
    // Providers reject requests that mix strict and non-strict tools, so
    // a tool that cannot be strict makes the whole request non-strict
    // (see tool_registry::get_schema).
    bool supports_strict() const override
    {
      return strict_schema_.has_value();
    }

    std::shared_ptr<agent::tool_interface> clone() const override
    {
      return std::make_shared<mcp_tool>(client_, name_, description_, input_schema_);
    }

  private:
    std::shared_ptr<mcp_client_interface> client_;
    std::string name_;
    std::string description_;
    json input_schema_;
    std::optional<json> strict_schema_;
  };

} // namespace mistral::mcp

#endif // MISTRAL_MCP_TOOL_H
