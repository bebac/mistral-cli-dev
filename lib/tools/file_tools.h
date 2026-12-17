#ifndef MISTRAL_FILE_TOOLS_H
#define MISTRAL_FILE_TOOLS_H

#include <dripcore/awaitable.h>
#include <nlohmann/json.hpp>

#include <functional>
#include <string>

namespace mistral::tools
{
  using json = nlohmann::ordered_json;

  // Guard applied to read_file, so one tool call cannot fill the context
  // window with a huge file (third_party/nlohmann/json.hpp is ~25k lines).
  struct read_guard_settings
  {
    // Maximum number of lines a single read may return. A whole-file read
    // of a longer file is refused; a range read is truncated to the first
    // max_lines lines of the range. 0 disables the line limit.
    int max_lines = 1000;

    // Maximum number of source bytes a single read may return, including
    // original line endings. Line-number prefixes and a newline added to an
    // unterminated final line are rendering overhead and are not counted.
    // The line limit alone does not bound context: a minified bundle or a
    // one-line JSON file has few lines and megabytes of text. A whole-file
    // read of a larger file is refused; a range read stops at the last
    // line that fits, or - when a single line is over the limit on its own
    // - returns a UTF-8-safe prefix of that line. 0 disables the byte
    // limit.
    int max_bytes = 64 * 1024;

    // Maximum number of bytes of outline text kept from the hook. The
    // hook is meant to be a summary, so a runaway command must not become
    // the very context problem the guard exists to prevent. 0 = no cap.
    int max_outline_bytes = 16 * 1024;
  };

  // Produces a structural summary of a file (an outline of its symbols) to
  // return instead of the content when a whole-file read is refused.
  // Returns an empty string when it cannot summarise the file, in which
  // case read_file reports its chunked-read hint alone.
  using outline_hook = std::function<dripcore::awaitable<std::string>(const std::string& path)>;

  class file_tools
  {
  public:
    explicit file_tools(read_guard_settings settings = {});

    // Install the outline hook used when a whole-file read is refused.
    // Without a hook such a read fails with the chunked-read hint only.
    void set_outline_hook(outline_hook hook);

    // Read file content with optional line range.
    //
    // A whole-file read (line_from and line_to both 0) of a file over
    // max_lines or max_bytes is refused: the response carries "error" and
    // a "hint" naming the line range to request instead, plus the hook's
    // "outline" when one is installed. A range read over either limit is
    // truncated and reports "next_line".
    dripcore::awaitable<json> read_file(std::string path, int line_from, int line_to);

    // List files in a directory.
    dripcore::awaitable<std::string> list_files(std::string path, bool recursive, int max_depth);

    // Write to a file (simple overwrite for V1).
    dripcore::awaitable<json> write_file(std::string path, std::string content);

  private:
    read_guard_settings settings_;
    outline_hook outline_hook_;
  };

} // namespace mistral::tools

#endif // MISTRAL_FILE_TOOLS_H
