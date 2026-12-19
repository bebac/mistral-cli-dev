#include "api/providers/openai_provider.h"

namespace mistral::api
{
  json openai_provider::serialize_message(const message& m, bool include_thinking) const
  {
    // OpenAI-compatible format always uses reasoning_content for thinking,
    // so include_thinking has no effect here.
    (void)include_thinking;
    return message_to_json_openai_compatible(m);
  }

  void openai_provider::apply_request_fields(
    json& body,
    bool stream,
    const std::optional<std::string>& prompt_cache_key,
    const sampling_params& params
  ) const
  {
    (void)prompt_cache_key;
    (void)params;

    // OpenAI-compatible providers: request usage in stream
    if (stream)
    {
      body["stream_options"] = {{"include_usage", true}};
    }
  }

  void openai_provider::parse_delta_fields(const json& delta, stream_delta& result) const
  {
    // Handle OpenAI-compatible "reasoning_content" field (e.g. GreenPT / GLM).
    // Some providers send thinking/reasoning as a separate top-level string
    // field in the delta, rather than inside the content array.
    if (delta.contains("reasoning_content") && !delta["reasoning_content"].is_null())
    {
      const auto& reasoning_json = delta["reasoning_content"];
      if (reasoning_json.is_string())
      {
        std::string text = reasoning_json.get<std::string>();
        if (!text.empty())
        {
          message_content mc;
          mc.type = "thinking";
          mc.content = std::move(text);
          result.content.push_back(std::move(mc));
        }
      }
    }
  }

  void openai_provider::apply_messages(json& body, const std::vector<message>& messages) const
  {
    json messages_arr = json::array();
    for (const auto& msg : messages)
    {
      messages_arr.push_back(serialize_message(msg, true));

      // Tool messages may carry image blocks in memory, but
      // message_to_json_openai_compatible drops them for role "tool"
      // (OpenAI rejects image_url there). Relocate them into a synthetic
      // user message immediately after the tool message, with a text note
      // left in the tool result so the model can correlate them.
      if (msg.role == "tool")
      {
        std::vector<message_content> images;
        for (const auto& mc : msg.content)
        {
          if (mc.type == "image_url" && mc.image_url)
            images.push_back(mc);
        }
        if (!images.empty())
        {
          message note;
          note.role = "user";
          message_content text_mc;
          text_mc.type = "text";
          text_mc.content = "[image from tool '" + msg.name.value_or("") + "' attached below]";
          note.content.push_back(std::move(text_mc));
          note.content.insert(note.content.end(), images.begin(), images.end());
          messages_arr.push_back(serialize_message(note, true));
        }
      }
    }
    body["messages"] = messages_arr;
  }
} // namespace mistral::api