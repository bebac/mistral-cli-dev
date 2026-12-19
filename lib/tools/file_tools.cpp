#include "tools/file_tools.h"

#include "common/image_utils.h"
#include "common/string_utils.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string_view>
#include <utility>

namespace fs = std::filesystem;

namespace mistral::tools
{
  namespace
  {
    // Count the lines of a file without keeping its content: one per '\n'
    // plus a final unterminated line. Returns -1 when the file cannot be
    // read.
    int count_lines(const std::string& path)
    {
      std::ifstream file(path, std::ios::binary);
      if (!file)
      {
        return -1;
      }

      int lines = 0;
      bool ends_with_newline = true;
      std::array<char, 64 * 1024> buffer;

      while (file.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || file.gcount() > 0)
      {
        const std::streamsize read = file.gcount();
        for (std::streamsize i = 0; i < read; ++i)
        {
          if (buffer[static_cast<std::size_t>(i)] == '\n')
          {
            ++lines;
          }
        }
        ends_with_newline = read > 0 && buffer[static_cast<std::size_t>(read - 1)] == '\n';
        if (!file)
        {
          break;
        }
      }

      if (!ends_with_newline)
      {
        ++lines;
      }
      return lines;
    }

    // Cut `text` to at most `max_bytes` bytes without splitting a UTF-8
    // sequence. Tool results are serialised with nlohmann::json's strict
    // UTF-8 handler, which throws on a half character, so a byte cut must
    // land on a character boundary.
    void truncate_utf8(std::string& text, std::size_t max_bytes)
    {
      if (text.size() <= max_bytes)
      {
        return;
      }

      // Back off over continuation bytes (10xxxxxx) to the lead byte of
      // the character that straddles the cut.
      std::size_t cut = max_bytes;
      while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
      {
        --cut;
      }
      text.resize(cut);
    }

    // True when a hook's output is an actual summary rather than a
    // "cannot summarise this file" note. Outline tools often exit 0 and
    // print a note instead of failing: ast-outline emits "# note: ..." on
    // stdout in text mode, or a JSON {"error": ...} payload with --json,
    // for files whose extension it does not know. Both mean "no outline".
    bool is_usable_outline(const std::string& text)
    {
      const std::size_t first = text.find_first_not_of(" \t\r\n");
      if (first == std::string::npos)
      {
        return false; // empty
      }
      const std::string_view trimmed(text.data() + first, text.size() - first);

      if (trimmed.starts_with("# note:"))
      {
        return false;
      }
      if (trimmed.starts_with('{'))
      {
        try
        {
          const auto parsed = json::parse(std::string(trimmed));
          if (parsed.is_object() && parsed.contains("error"))
          {
            return false;
          }
        }
        catch (const std::exception&)
        {
          // Not JSON after all - treat it as plain text.
        }
      }
      return true;
    }
  } // namespace

  file_tools::file_tools(read_guard_settings settings) : settings_(settings)
  {
  }

  void file_tools::set_outline_hook(outline_hook hook)
  {
    outline_hook_ = std::move(hook);
  }

  dripcore::awaitable<json> file_tools::read_file(std::string path, int line_from, int line_to)
  {
    if (line_from > 0 && line_to > 0 && line_to < line_from)
    {
      co_return {{"error", std::format("line_to ({}) is before line_from ({})", line_to, line_from)}};
    }

    std::error_code ec;
    if (!fs::is_regular_file(path, ec))
    {
      co_return {{"error", std::format("cannot read '{}': not a regular file", path)}};
    }

    // Image files are returned as an image block, not as text: the model
    // needs an image_url content block, which base64-as-text cannot provide.
    if (auto mime = utils::mime_type_from_extension(path))
    {
      if (line_from > 0 || line_to > 0)
      {
        co_return {{"error", std::format("line_from/line_to do not apply to image files ('{}')", path)}};
      }
      const auto url = utils::load_image_data_url(path);
      if (!url)
      {
        co_return {{
          "error",
          std::format(
            "cannot read image '{}': unreadable or over the {} MB limit", path, utils::k_max_image_bytes / (1024 * 1024)
          )
        }};
      }
      // Split the data URL into mime + base64 for the images array; the
      // agent layer turns them into image_url content blocks.
      const auto comma = url->find(',');
      const std::string payload = url->substr(comma + 1);
      co_return json{
        {"path", path},
        {"mime_type", *mime},
        {"bytes", fs::file_size(path, ec)},
        {"images", json::array({json{{"mimeType", *mime}, {"data", payload}}})},
      };
    }

    // Binary files are refused explicitly: reading them as text would put
    // invalid UTF-8 into the tool result and abort the agent turn when the
    // result is serialized (see doc/draft/vision-image-support.md).
    if (!utils::is_text_file(path))
    {
      co_return {{"error", std::format("'{}' is a binary file; only text files can be read", path)}};
    }

    const int total_lines = count_lines(path);
    if (total_lines < 0)
    {
      co_return {{"error", std::format("cannot open file: {}", path)}};
    }

    const int max_lines = settings_.max_lines;
    const int max_bytes = settings_.max_bytes;
    const bool whole_file = line_from <= 0 && line_to <= 0;

    // Whole-file reads compare the raw source size with max_bytes. Range
    // reads account for source bytes below, excluding rendering overhead.
    std::uintmax_t total_bytes = fs::file_size(path, ec);
    if (ec)
    {
      total_bytes = 0;
      ec.clear();
    }

    // The active limits, phrased once for the refusal error and the
    // truncation hint so neither names a limit that is disabled.
    std::string limit_text;
    if (max_lines > 0 && max_bytes > 0)
    {
      limit_text = std::format("{} lines and {} source bytes", max_lines, max_bytes);
    }
    else if (max_lines > 0)
    {
      limit_text = std::format("{} lines", max_lines);
    }
    else
    {
      limit_text = std::format("{} source bytes", max_bytes);
    }

    const bool too_many_lines = max_lines > 0 && total_lines > max_lines;
    const bool too_many_bytes = max_bytes > 0 && total_bytes > static_cast<std::uintmax_t>(max_bytes);

    // A whole-file read of a file over either limit is refused rather than
    // truncated: a truncated body still costs the whole limit in context
    // and the agent has to re-read anyway. The hook's outline gives it the
    // line ranges to ask for instead.
    if (whole_file && (too_many_lines || too_many_bytes))
    {
      // A refusal returns no content, so it must not claim truncation
      // ("truncated" means content was cut, as in the range-read branch).
      json result = {{"path", path}, {"total_lines", total_lines}, {"total_bytes", total_bytes}};

      std::string outline;
      if (outline_hook_)
      {
        outline = co_await outline_hook_(path);
        if (!is_usable_outline(outline))
        {
          outline.clear();
        }
      }
      if (settings_.max_outline_bytes > 0 &&
          outline.size() > static_cast<std::size_t>(settings_.max_outline_bytes))
      {
        truncate_utf8(outline, static_cast<std::size_t>(settings_.max_outline_bytes));
        outline += "\n[outline truncated]\n";
      }

      if (outline.empty())
      {
        // No hook, or it produced nothing: the refusal is the whole answer.
        std::string over;
        if (too_many_lines && too_many_bytes)
        {
          over = std::format("{} lines and {} source bytes", total_lines, total_bytes);
        }
        else if (too_many_lines)
        {
          over = std::format("{} lines", total_lines);
        }
        else
        {
          over = std::format("{} source bytes", total_bytes);
        }
        result["error"] = std::format(
          "file has {}, over the limit of {} for a single read; its content was not returned", over, limit_text
        );
        // Name only what every build provides: the tree-sitter code tools
        // (find_symbol, ast_search, ...) are optional and absent from a
        // default build, so pointing at them would send the agent to tools
        // that are not registered. exec is always available and grep is
        // allow-listed by the shipped policy.
        std::string chunk_hint = "call read with a line range";
        if (max_lines > 0)
        {
          chunk_hint = std::format("call read with line_from=1, line_to={}", max_lines);
        }
        result["hint"] = std::format(
          "read it in chunks: {} and continue from the returned next_line; to locate the part you "
          "need first, search the file with exec (e.g. grep -n pattern path) or a code-search tool "
          "instead of reading it whole",
          chunk_hint
        );
      }
      else
      {
        result["outline"] = std::move(outline);
        // The outline already carries line ranges, so line_from/line_to is
        // the whole answer; do not name read_symbol, which a default build
        // does not register.
        result["hint"] = std::format(
          "the outline above lists the file's symbols with their line ranges; read the part you need "
          "with line_from/line_to (at most {} per call)",
          limit_text
        );
      }
      co_return result;
    }

    // Clamp the requested range to the line limit. The source-byte limit is
    // applied per line below, where the line content and its original line
    // ending are known.
    const int from = line_from > 0 ? line_from : 1;
    int to = line_to > 0 ? std::min(line_to, total_lines) : total_lines;
    bool truncated = false;
    if (max_lines > 0 && to - from + 1 > max_lines)
    {
      to = from + max_lines - 1;
      truncated = true;
    }

    std::ifstream file(path);
    if (!file)
    {
      co_return {{"error", std::format("cannot open file: {}", path)}};
    }

    std::string line;
    std::ostringstream content;
    std::size_t bytes = 0;
    int line_num = 0;
    int lines_read = 0;
    int next_line = 0; // first line not fully returned
    bool line_cut = false;

    while (std::getline(file, line))
    {
      ++line_num;

      if (line_num < from)
        continue;
      if (line_num > to)
        break;

      // Count source bytes only, including the original line ending when
      // present. Line-number prefixes and a newline added to an unterminated
      // final line are rendering overhead and do not count toward max_bytes.
      const std::size_t line_ending_bytes = file.eof() ? 0 : 1;
      const std::size_t source_bytes = line.size() + line_ending_bytes;
      if (max_bytes > 0 && bytes + source_bytes > static_cast<std::size_t>(max_bytes))
      {
        truncated = true;
        if (lines_read == 0)
        {
          // The first line alone is over the limit - a minified file is
          // one line. Return a prefix of it rather than nothing, so the
          // agent at least sees what kind of line it is.
          const std::size_t max_line_bytes = static_cast<std::size_t>(max_bytes) - line_ending_bytes;
          truncate_utf8(line, max_line_bytes);
          content << line_num << "|" << line << "\n";
          ++lines_read;
          line_cut = true;
          next_line = line_num + 1;
        }
        else
        {
          next_line = line_num;
        }
        break;
      }

      content << line_num << "|" << line << "\n";
      bytes += source_bytes;
      ++lines_read;
    }

    json result = {
      {"path", path},
      {"total_lines", total_lines},
      {"total_bytes", total_bytes},
      {"lines_read", lines_read},
      {"content", content.str()},
      {"truncated", truncated}
    };

    if (truncated)
    {
      // The line clamp leaves next_line at 0; the byte limit sets it.
      if (next_line == 0)
      {
        next_line = to + 1;
      }
      result["next_line"] = next_line;
      if (line_cut)
      {
        result["hint"] = std::format(
          "line {} alone is over the source-byte limit of {} bytes; only its beginning was returned - use exec "
          "(e.g. cut -c or grep -o) to inspect the rest of that line",
          next_line - 1,
          max_bytes
        );
      }
      else
      {
        result["hint"] = std::format(
          "the read was cut at the limit of {}; continue with line_from={}", limit_text, next_line
        );
      }
    }
    // A whole-file read of an empty file legitimately reads nothing; only
    // a range read that starts past the end deserves the hint.
    else if (!whole_file && lines_read == 0 && from > total_lines)
    {
      result["hint"] = std::format("file has only {} lines; line_from={} is past the end", total_lines, from);
    }

    co_return result;
  }

  dripcore::awaitable<std::string> file_tools::list_files(std::string path, bool recursive, int max_depth)
  {
    std::ostringstream out;

    try
    {
      fs::path base(path);

      if (!fs::exists(base))
      {
        co_return std::format("error: path '{}' does not exist", path);
      }

      if (!fs::is_directory(base))
      {
        co_return std::format("error: '{}' is not a directory", path);
      }

      auto append_entry = [&](const fs::directory_entry& entry, const fs::path& base_path) {
        auto rel = fs::relative(entry.path(), base_path);
        char type = 'f';
        if (entry.is_directory())
          type = 'd';
        else if (entry.is_symlink())
          type = 'l';

        out << type << " ";
        if (entry.is_regular_file())
        {
          out << std::format("{:>8} ", entry.file_size());
        }
        else
        {
          out << "       - ";
        }
        out << rel.string() << "\n";
      };

      if (recursive)
      {
        for (const auto& entry : fs::recursive_directory_iterator(base))
        {
          if (max_depth > 0)
          {
            auto rel = fs::relative(entry.path(), base);
            int depth = std::distance(rel.begin(), rel.end());
            if (depth > max_depth)
              continue;
          }
          append_entry(entry, base);
        }
      }
      else
      {
        for (const auto& entry : fs::directory_iterator(base))
        {
          append_entry(entry, base);
        }
      }
    }
    catch (const std::exception& e)
    {
      co_return std::format("error: {}", e.what());
    }

    co_return out.str();
  }

  dripcore::awaitable<json> file_tools::write_file(std::string path, std::string content)
  {
    try
    {
      // Create parent directories if needed.
      fs::path p(path);
      if (p.has_parent_path())
      {
        fs::create_directories(p.parent_path());
      }

      std::ofstream file(path, std::ios::binary);
      if (!file)
      {
        co_return {{"error", std::format("cannot open file for writing: {}", path)}};
      }
      file << content;
      file.close();

      co_return {{"status", "ok"}, {"path", path}, {"bytes_written", static_cast<int>(content.size())}};
    }
    catch (const std::exception& e)
    {
      co_return {{"error", e.what()}};
    }
  }

} // namespace mistral::tools
