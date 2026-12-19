#ifndef MISTRAL_AT_MENTIONS_H
#define MISTRAL_AT_MENTIONS_H

#include "api/types.h"
#include "common/image_utils.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

namespace mistral::agent
{
  // Result of scanning user input for @<path> mentions.
  struct at_mentions
  {
    // Input text with resolved image mentions replaced by "[image: <path>]".
    std::string text;
    // Image blocks for each resolved mention (image_url = data URL,
    // image_ref = absolute path for chat-file persistence).
    std::vector<api::message_content> images;
    // Human-readable notes about mentions that could not be attached
    // (e.g. image over the size cap).
    std::vector<std::string> warnings;
  };

  // Scan input for @<path> tokens. A token is a maximal run of non-whitespace
  // characters after '@' (a preceding backslash escapes it: "\@" is literal).
  // Resolution rules:
  // - path exists and has a supported image extension → attach an image_url
  //   block (data URL capped at utils::k_max_image_bytes) and replace the
  //   mention in the text with "[image: <path>]";
  // - path exists but is not an image → leave the token untouched (reserved
  //   for the future bare-@ file-reference feature);
  // - path does not exist → leave the token untouched (e.g. email addresses).
  inline at_mentions parse_at_mentions(const std::string& input)
  {
    namespace fs = std::filesystem;
    at_mentions result;
    result.text.reserve(input.size());

    auto expand = [](std::string p) -> std::string {
      if (p.size() >= 2 && p[0] == '~' && p[1] == '/')
      {
        if (const char* home = std::getenv("HOME")) {
          return std::string(home) + p.substr(1);
        }
      }
      return p;
    };

    std::size_t i = 0;
    while (i < input.size())
    {
      char c = input[i];
      if (c == '\\' && i + 1 < input.size() && input[i + 1] == '@')
      {
        result.text += '@';
        i += 2;
        continue;
      }
      if (c != '@' || i + 1 >= input.size() || std::isspace(static_cast<unsigned char>(input[i + 1])))
      {
        result.text += c;
        ++i;
        continue;
      }
      // Candidate token: run of non-whitespace after '@'.
      std::size_t end = i + 1;
      while (end < input.size() && !std::isspace(static_cast<unsigned char>(input[end])))
        ++end;
      std::string token = input.substr(i + 1, end - i - 1);

      std::error_code ec;
      const std::string resolved = expand(token);
      if (!token.empty() && fs::is_regular_file(resolved, ec))
      {
        if (utils::is_image_path(resolved))
        {
          if (auto url = utils::load_image_data_url(resolved))
          {
            api::message_content mc;
            mc.type = "image_url";
            mc.image_url = std::move(url);
            mc.image_ref = fs::absolute(resolved, ec).string();
            result.images.push_back(std::move(mc));
            result.text += std::format("[image: {}]", token);
            i = end;
            continue;
          }
          // Over the size cap or unreadable: keep the token, warn.
          result.warnings.push_back(std::format(
            "image '{}' was not attached: unreadable or over the {} MB limit", token, utils::k_max_image_bytes / (1024 * 1024)
          ));
        }
        // Existing non-image file: leave untouched for now.
      }
      // Unknown token (emails, etc.): leave untouched.
      result.text += c;
      ++i;
    }

    return result;
  }

} // namespace mistral::agent

#endif // MISTRAL_AT_MENTIONS_H
