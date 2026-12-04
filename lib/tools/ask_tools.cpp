#include "tools/ask_tools.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <sstream>

namespace mistral::tools
{
namespace
{
  // Word-wrap text to at most width columns: the first line gets
  // first_indent, continuation lines get cont_indent. Embedded newlines
  // are kept; each paragraph wraps separately.
  std::string wrap_text(const std::string& text, size_t width, const std::string& first_indent, const std::string& cont_indent)
  {
    std::ostringstream out;
    bool first_line = true;
    size_t pos = 0;
    while (pos < text.size())
    {
      const size_t nl = text.find('\n', pos);
      const std::string paragraph = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      pos = (nl == std::string::npos) ? text.size() : nl + 1;

      const std::string& indent = first_line ? first_indent : cont_indent;
      out << indent;
      size_t col = indent.size();
      std::istringstream words(paragraph);
      std::string word;
      bool first_word = true;
      while (words >> word)
      {
        if (!first_word && col + 1 + word.size() > width)
        {
          out << "\n" << cont_indent;
          col = cont_indent.size();
        }
        else if (!first_word)
        {
          out << " ";
          ++col;
        }
        out << word;
        col += word.size();
        first_word = false;
      }
      first_line = false;
      if (nl != std::string::npos)
        out << "\n";
    }
    return out.str();
  }
} // namespace

  void ask_tools::set_prompt_handler(prompt_handler_fn handler)
  {
    prompt_handler_ = std::move(handler);
  }

  std::string ask_tools::format_prompt(
    const std::string& question,
    const std::string& context,
    const std::vector<std::string>& options,
    const std::string& recommendation
  )
  {
    // Wrap at a fixed width so a long option does not render as one huge
    // line in the console (the TUI content area wraps on its own).
    constexpr size_t k_width = 100;

    std::ostringstream oss;
    oss << "\n[QUESTION FROM AGENT]\n";
    oss << wrap_text(question, k_width, "  ", "  ") << "\n";
    if (!context.empty())
    {
      oss << "\n" << wrap_text("Context: " + context, k_width, "  ", "  ") << "\n";
    }
    if (!options.empty())
    {
      oss << "\n  Options:\n";
      int i = 1;
      for (const auto& opt : options)
      {
        oss << wrap_text(opt, k_width, "    " + std::to_string(i) + ". ", "      ") << "\n";
        ++i;
      }
    }
    if (!recommendation.empty())
    {
      oss << "\n" << wrap_text("Recommendation: " + recommendation, k_width, "  ", "  ") << "\n";
    }
    if (!options.empty())
    {
      oss << "\n  Reply with the option number (1-based, as listed above) "
             "or the full option text.\n";
    }
    return oss.str();
  }

  std::optional<std::string> ask_tools::match_option(const std::string& answer, const std::vector<std::string>& options)
  {
    if (options.empty())
    {
      return std::nullopt;
    }

    // Trim surrounding whitespace.
    size_t first = answer.find_first_not_of(" \t\n\r");
    if (first == std::string::npos)
    {
      return std::nullopt;
    }
    size_t last = answer.find_last_not_of(" \t\n\r");
    std::string trimmed = answer.substr(first, last - first + 1);

    // Parse a leading integer. The answer may be just the number ("2"), or
    // the number followed by a delimiter and free text ("3, I think",
    // "1. With a note") - the human was shown a numbered list, so a leading
    // number refers to an option. Digits glued to letters ("2nd") do not.
    size_t digits_end = 0;
    while (digits_end < trimmed.size() && std::isdigit(static_cast<unsigned char>(trimmed[digits_end])) != 0)
    {
      ++digits_end;
    }
    if (digits_end == 0)
    {
      return std::nullopt;
    }
    if (digits_end < trimmed.size())
    {
      const unsigned char c = static_cast<unsigned char>(trimmed[digits_end]);
      const bool delimiter = std::isspace(c) != 0 || c == ',' || c == '.' || c == ')' || c == ':' || c == ';' || c == '-';
      if (!delimiter)
      {
        return std::nullopt;
      }
    }

    int n = 0;
    auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + digits_end, n);
    if (ec != std::errc() || ptr != trimmed.data() + digits_end)
    {
      return std::nullopt;
    }

    // Options are rendered 1-based; reject 0 and out-of-range values.
    if (n < 1 || static_cast<size_t>(n) > options.size())
    {
      return std::nullopt;
    }

    return options[static_cast<size_t>(n) - 1];
  }

  std::optional<std::string> ask_tools::options_hint(const std::vector<std::string>& options)
  {
    // An option longer than this is a wall of text, not one choice.
    constexpr size_t k_max_option_length = 300;

    for (const auto& opt : options)
    {
      bool malformed = opt.size() > k_max_option_length || opt.find('\n') != std::string::npos;

      // Numbered sub-list inside the option, e.g. "1) foo 2) bar" (the
      // digit must start the option or follow whitespace, so "(1)" in
      // prose does not trigger).
      for (size_t i = 0; !malformed && i + 1 < opt.size(); ++i)
      {
        if (std::isdigit(static_cast<unsigned char>(opt[i])) != 0 && opt[i + 1] == ')' &&
            (i == 0 || std::isspace(static_cast<unsigned char>(opt[i - 1])) != 0))
        {
          malformed = true;
        }
      }

      // Inline alternative marker, e.g. "X (recommended). Alternative: Y".
      if (!malformed)
      {
        std::string lower = opt;
        std::transform(
          lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }
        );
        if (lower.find("alternative:") != std::string::npos)
        {
          malformed = true;
        }
      }

      if (malformed)
      {
        return std::string(
          "Note: `options` must be one short, self-contained choice per entry - the human "
          "answers by number. At least one option looks like it embeds several questions or "
          "alternatives. Re-ask with one decision per ask_user call and 2-5 short options, "
          "one per choice."
        );
      }
    }
    return std::nullopt;
  }

  dripcore::awaitable<json> ask_tools::ask_user(
    std::string question,
    std::string context,
    std::vector<std::string> options,
    std::string recommendation
  )
  {
    if (!prompt_handler_)
    {
      co_return json{
        {"status", "unavailable"},
        {"message",
         "No human is available to answer right now. Proceed with your "
         "best judgment, state the assumption you made, and flag it "
         "clearly in your final response."}
      };
    }

    // The prompt handler tags the message as an ask prompt itself, so no
    // transport prefix is needed here.
    std::string answer = co_await prompt_handler_(format_prompt(question, context, options, recommendation));

    if (answer.empty())
    {
      co_return json{
        {"status", "skipped"},
        {"message",
         "The human skipped this question (empty answer). Proceed with "
         "your best judgment, state the assumption you made, and flag "
         "it clearly in your final response."}
      };
    }

    // Resolve a numeric answer (1-based, matching the rendered option
    // list) to the option text, so a raw answer like "5" or "2, because
    // ..." is never ambiguous about 0- vs 1-indexing.
    json result{{"status", "answered"}, {"answer", answer}, {"matched_option", nullptr}};
    if (auto matched = match_option(answer, options))
    {
      result["matched_option"] = *matched;
    }
    // If the options list looks like a wall of text rather than one
    // choice per entry, say so in the tool result so the model can
    // re-ask properly within the same session.
    if (auto hint = options_hint(options))
    {
      result["note"] = *hint;
    }
    co_return result;
  }
} // namespace mistral::tools
