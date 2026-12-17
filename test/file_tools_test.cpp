#include "tools/file_tools.h"

#include <doctest/doctest.h>

#include <dripcore/scheduler.h>
#include <dripcore/task.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

namespace fs = std::filesystem;

namespace mistral::tools
{
  namespace
  {
    // Runs one read_file call on a scheduler and stores its JSON.
    class read_task : public dripcore::task
    {
    public:
      read_task(file_tools& tools, std::string path, int line_from, int line_to, json& out)
        : tools_(tools), path_(std::move(path)), line_from_(line_from), line_to_(line_to), out_(out)
      {
      }

      dripcore::awaitable<> body() override
      {
        out_ = co_await tools_.read_file(path_, line_from_, line_to_);
        co_return;
      }

    private:
      file_tools& tools_;
      std::string path_;
      int line_from_;
      int line_to_;
      json& out_;
    };

    json run_read(file_tools& tools, const std::string& path, int line_from = 0, int line_to = 0)
    {
      json result;
      dripcore::scheduler scheduler;
      scheduler.spawn<read_task>(tools, path, line_from, line_to, result);
      scheduler.run();
      return result;
    }

    fs::path test_dir()
    {
      return fs::temp_directory_path() / "mistral-file-tools-test";
    }

    // Writes `lines` numbered lines to test_dir()/name and returns the path.
    std::string write_lines(const std::string& name, int lines)
    {
      const fs::path dir = test_dir();
      fs::create_directories(dir);
      const fs::path path = dir / name;
      std::ofstream out(path);
      for (int i = 1; i <= lines; ++i)
      {
        out << "line " << i << "\n";
      }
      return path.string();
    }

    // Writes `lines` lines of `width` characters each to test_dir()/name.
    std::string write_long_lines(const std::string& name, int lines, int width)
    {
      const fs::path dir = test_dir();
      fs::create_directories(dir);
      const fs::path path = dir / name;
      std::ofstream out(path);
      const std::string filler(static_cast<std::size_t>(width), 'x');
      for (int i = 1; i <= lines; ++i)
      {
        out << filler << "\n";
      }
      return path.string();
    }

    // A hook that records whether it ran and returns a fixed outline.
    outline_hook recording_hook(std::string text, bool& called)
    {
      return [text = std::move(text), &called](const std::string&) -> dripcore::awaitable<std::string> {
        called = true;
        co_return text;
      };
    }
  } // namespace

  TEST_CASE("file_tools::read_file returns a short file whole")
  {
    const std::string path = write_lines("short.txt", 10);

    file_tools tools;
    const json result = run_read(tools, path);

    CHECK_FALSE(result.contains("error"));
    CHECK(result["total_lines"] == 10);
    CHECK(result["lines_read"] == 10);
    CHECK(result["truncated"] == false);
    CHECK(result["content"].get<std::string>().find("10|line 10") != std::string::npos);
  }

  TEST_CASE("file_tools::read_file returns an empty file whole without a hint")
  {
    const fs::path path = test_dir() / "empty.txt";
    {
      std::ofstream out(path);
    }

    file_tools tools;
    const json result = run_read(tools, path.string());

    CHECK_FALSE(result.contains("error"));
    // Reading an empty file whole legitimately reads nothing; the
    // past-the-end hint is only for range reads.
    CHECK_FALSE(result.contains("hint"));
    CHECK(result["total_lines"] == 0);
    CHECK(result["lines_read"] == 0);
    CHECK(result["truncated"] == false);
    CHECK(result["content"].get<std::string>().empty());
  }

  TEST_CASE("file_tools::read_file refuses a whole-file read over the limit")
  {
    const std::string path = write_lines("long.txt", 40);

    file_tools tools(read_guard_settings{.max_lines = 20});
    const json result = run_read(tools, path);

    CHECK(result.contains("error"));
    // A refusal returns nothing, so it must not claim truncation.
    CHECK_FALSE(result.contains("truncated"));
    CHECK(result["total_lines"] == 40);
    CHECK_FALSE(result.contains("content"));
    CHECK_FALSE(result.contains("outline"));
    const std::string hint = result["hint"].get<std::string>();
    CHECK(hint.find("line_from=1") != std::string::npos);

    // The hint may only name tools a default build provides. The
    // tree-sitter code tools are optional (MISTRAL_ENABLE_TREE_SITTER,
    // off by default), so pointing at them would send the agent to tools
    // that are not registered.
    CHECK(hint.find("grep") != std::string::npos);
    CHECK(hint.find("find_symbol") == std::string::npos);
    CHECK(hint.find("ast_search") == std::string::npos);
    CHECK(hint.find("read_symbol") == std::string::npos);
  }

  TEST_CASE("file_tools::read_file returns the outline hook's output instead of content")
  {
    const std::string path = write_lines("hooked.txt", 40);

    bool called = false;
    file_tools tools(read_guard_settings{.max_lines = 20});
    tools.set_outline_hook(recording_hook("class foo  L1-10", called));

    const json result = run_read(tools, path);

    CHECK(called);
    CHECK_FALSE(result.contains("error"));
    // A refusal returns nothing, so it must not claim truncation.
    CHECK_FALSE(result.contains("truncated"));
    CHECK(result["outline"] == "class foo  L1-10");
    CHECK_FALSE(result.contains("content"));

    const std::string hint = result["hint"].get<std::string>();
    CHECK(hint.find("line_from") != std::string::npos);
    CHECK(hint.find("read_symbol") == std::string::npos);
  }

  TEST_CASE("file_tools::read_file falls back to the hint when the hook returns nothing")
  {
    const std::string path = write_lines("empty-hook.txt", 40);

    bool called = false;
    file_tools tools(read_guard_settings{.max_lines = 20});
    tools.set_outline_hook(recording_hook("", called));

    const json result = run_read(tools, path);

    CHECK(called);
    CHECK(result.contains("error"));
    CHECK_FALSE(result.contains("outline"));
    CHECK(result.contains("hint"));
  }

  TEST_CASE("file_tools::read_file ignores a text-mode note from the hook")
  {
    // ast-outline exits 0 and prints this on stdout for an extension it
    // does not know, so the hook returns it as if it were an outline.
    const std::string path = write_lines("note.txt", 40);

    bool called = false;
    file_tools tools(read_guard_settings{.max_lines = 20});
    tools.set_outline_hook(
      recording_hook("# note: no files found matching supported extensions: ['.py', '.cpp']\n", called)
    );

    const json result = run_read(tools, path);

    CHECK(called);
    CHECK(result.contains("error"));
    CHECK_FALSE(result.contains("outline"));
    CHECK(result.contains("hint"));
  }

  TEST_CASE("file_tools::read_file ignores a JSON error payload from the hook")
  {
    // ast-outline --json emits {"error": {"notes": [...]}} with no "files"
    // key for a file it cannot parse.
    const std::string path = write_lines("json-note.txt", 40);

    bool called = false;
    file_tools tools(read_guard_settings{.max_lines = 20});
    tools.set_outline_hook(
      recording_hook("{\n  \"tool\": \"ast-outline\",\n  \"error\": {\"notes\": [\"no files found\"]}\n}\n", called)
    );

    const json result = run_read(tools, path);

    CHECK(called);
    CHECK(result.contains("error"));
    CHECK_FALSE(result.contains("outline"));
  }

  TEST_CASE("file_tools::read_file accepts JSON without an error key as an outline")
  {
    const std::string path = write_lines("json-ok.txt", 40);

    bool called = false;
    file_tools tools(read_guard_settings{.max_lines = 20});
    tools.set_outline_hook(recording_hook("{\"files\": [{\"path\": \"x\"}]}", called));

    const json result = run_read(tools, path);

    CHECK(called);
    CHECK_FALSE(result.contains("error"));
    CHECK(result.contains("outline"));
  }

  TEST_CASE("file_tools::read_file truncates a range longer than the limit")
  {
    const std::string path = write_lines("range.txt", 100);

    file_tools tools(read_guard_settings{.max_lines = 20});
    const json result = run_read(tools, path, 1, 100);

    CHECK_FALSE(result.contains("error"));
    CHECK(result["lines_read"] == 20);
    CHECK(result["truncated"] == true);
    CHECK(result["next_line"] == 21);

    const std::string content = result["content"].get<std::string>();
    CHECK(content.find("20|line 20") != std::string::npos);
    CHECK(content.find("21|line 21") == std::string::npos);
  }

  TEST_CASE("file_tools::read_file refuses a whole-file read over the byte limit")
  {
    // Few lines, many bytes: the line limit alone would let this through.
    const std::string path = write_long_lines("wide.txt", 3, 1000);

    file_tools tools(read_guard_settings{.max_lines = 1000, .max_bytes = 1024});
    const json result = run_read(tools, path);

    CHECK(result.contains("error"));
    CHECK_FALSE(result.contains("content"));
    CHECK(result["total_bytes"] > 1024);
    CHECK(result["hint"].get<std::string>().find("grep") != std::string::npos);
  }

  TEST_CASE("file_tools::read_file excludes line-number prefixes from the byte limit")
  {
    const fs::path path = test_dir() / "source-byte-limit.txt";
    fs::create_directories(test_dir());
    {
      std::ofstream out(path, std::ios::binary);
      out << "a\na\na\n";
    }

    // Six source bytes produce twelve returned bytes after adding prefixes.
    file_tools exact(read_guard_settings{.max_lines = 1000, .max_bytes = 6});
    const json exact_fit = run_read(exact, path.string());

    CHECK_FALSE(exact_fit.contains("error"));
    CHECK(exact_fit["lines_read"] == 3);
    CHECK(exact_fit["truncated"] == false);
    CHECK(exact_fit["content"].get<std::string>().size() == 12);

    file_tools refused(read_guard_settings{.max_lines = 1000, .max_bytes = 5});
    const json refusal = run_read(refused, path.string());

    CHECK(refusal.contains("error"));
    CHECK_FALSE(refusal.contains("content"));
    CHECK(refusal["total_bytes"] == 6);
  }

  TEST_CASE("file_tools::read_file counts an original final newline in range reads")
  {
    const fs::path path = test_dir() / "terminated-range-byte-limit.txt";
    fs::create_directories(test_dir());
    {
      std::ofstream out(path, std::ios::binary);
      out << "a\na\na\n";
    }

    // The first two lines consume 4 source bytes. The final line and its
    // original newline consume 2 more, so they do not fit in a 5-byte range.
    file_tools tools(read_guard_settings{.max_lines = 1000, .max_bytes = 5});
    const json result = run_read(tools, path.string(), 1, 3);

    CHECK_FALSE(result.contains("error"));
    CHECK(result["truncated"] == true);
    CHECK(result["lines_read"] == 2);
    CHECK(result["next_line"] == 3);
    CHECK(result["content"].get<std::string>().size() == 8);
  }

  TEST_CASE("file_tools::read_file excludes an added final newline from the byte limit")
  {
    const fs::path path = test_dir() / "unterminated-byte-limit.txt";
    fs::create_directories(test_dir());
    {
      std::ofstream out(path, std::ios::binary);
      out << "a\na\na";
    }

    // The source is 5 bytes. Rendering adds three prefixes and a final
    // newline, but neither kind of overhead counts toward max_bytes.
    file_tools tools(read_guard_settings{.max_lines = 1000, .max_bytes = 5});
    const json result = run_read(tools, path.string());

    CHECK_FALSE(result.contains("error"));
    CHECK(result["total_bytes"] == 5);
    CHECK(result["lines_read"] == 3);
    CHECK(result["truncated"] == false);
    CHECK(result["content"].get<std::string>().size() == 12);
  }

  TEST_CASE("file_tools::read_file truncates a range over the byte limit")
  {
    const std::string path = write_long_lines("wide-range.txt", 100, 100);

    file_tools tools(read_guard_settings{.max_lines = 1000, .max_bytes = 500});
    const json result = run_read(tools, path, 1, 100);

    CHECK_FALSE(result.contains("error"));
    CHECK(result["truncated"] == true);
    CHECK(result["lines_read"] == 4); // 4 * (100 source bytes + newline)
    CHECK(result["content"].get<std::string>().size() == 412); // Plus 4 * 2 prefix bytes
    CHECK(result["next_line"] == 5);
    CHECK(result["hint"].get<std::string>().find("source bytes") != std::string::npos);
  }

  TEST_CASE("file_tools::read_file cuts a single over-long line on a UTF-8 boundary")
  {
    // One line of multi-byte characters, longer than the byte limit: the
    // returned prefix must not split a character, or json::dump() (strict
    // UTF-8) throws when the tool result is serialised.
    const fs::path path = test_dir() / "wide-line.txt";
    {
      std::ofstream out(path);
      for (int i = 0; i < 200; ++i)
      {
        out << "\xC3\xA9"; // e-acute, two bytes
      }
      out << "\n";
    }

    file_tools tools(read_guard_settings{.max_lines = 1000, .max_bytes = 101});
    const json result = run_read(tools, path, 1, 1);

    CHECK(result["truncated"] == true);
    CHECK(result["lines_read"] == 1);
    CHECK(result["next_line"] == 2);
    // 101 source bytes (100 UTF-8 bytes plus the original newline), plus
    // the two-byte "1|" prefix which is excluded from the limit.
    CHECK(result["content"].get<std::string>().size() == 103);
    CHECK(result["hint"].get<std::string>().find("source-byte limit") != std::string::npos);
    CHECK(result["hint"].get<std::string>().find("cut -c") != std::string::npos);
    CHECK_NOTHROW(result.dump());
  }

  TEST_CASE("file_tools::read_file truncates the outline on a UTF-8 boundary")
  {
    const std::string path = write_lines("outline-utf8.txt", 40);

    std::string outline;
    for (int i = 0; i < 8; ++i)
    {
      outline += "\xC3\xA9"; // e-acute, two bytes
    }

    bool called = false;
    read_guard_settings settings;
    settings.max_lines = 20;
    settings.max_outline_bytes = 11;
    file_tools tools(settings);
    tools.set_outline_hook(recording_hook(outline, called));

    const json result = run_read(tools, path);

    CHECK(called);
    REQUIRE(result.contains("outline"));
    // 11 bytes would split the sixth character; the cut backs off to 10.
    CHECK(result["outline"].get<std::string>().starts_with("\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9"));
    CHECK_NOTHROW(result.dump());
  }

  TEST_CASE("file_tools::read_file does not call the hook for a range read")
  {
    const std::string path = write_lines("range-hook.txt", 100);

    bool called = false;
    file_tools tools(read_guard_settings{.max_lines = 20});
    tools.set_outline_hook(recording_hook("outline", called));

    const json result = run_read(tools, path, 5, 10);

    CHECK_FALSE(called);
    CHECK(result["lines_read"] == 6);
    CHECK(result["truncated"] == false);
    CHECK(result["content"].get<std::string>().find("5|line 5") != std::string::npos);
  }

  TEST_CASE("file_tools::read_file with max_lines 0 disables the guard")
  {
    const std::string path = write_lines("unguarded.txt", 50);

    file_tools tools(read_guard_settings{.max_lines = 0});
    const json result = run_read(tools, path);

    CHECK_FALSE(result.contains("error"));
    CHECK(result["lines_read"] == 50);
    CHECK(result["truncated"] == false);
  }

  TEST_CASE("file_tools::read_file rejects a missing file and a directory")
  {
    file_tools tools;

    const json missing = run_read(tools, (test_dir() / "does-not-exist.txt").string());
    CHECK(missing.contains("error"));

    fs::create_directories(test_dir());
    const json directory = run_read(tools, test_dir().string());
    CHECK(directory.contains("error"));
  }

  TEST_CASE("file_tools::read_file rejects an inverted range")
  {
    const std::string path = write_lines("inverted.txt", 10);

    file_tools tools;
    const json result = run_read(tools, path, 8, 3);

    CHECK(result.contains("error"));
  }

  TEST_CASE("file_tools::read_file reports a range past the end of the file")
  {
    const std::string path = write_lines("past-end.txt", 10);

    file_tools tools;
    const json result = run_read(tools, path, 50, 60);

    CHECK(result["lines_read"] == 0);
    CHECK(result.contains("hint"));
  }
} // namespace mistral::tools
