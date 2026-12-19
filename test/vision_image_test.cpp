#include "agent/agent_config.h"
#include "agent/at_mentions.h"
#include "agent/conversation.h"
#include "api/provider_registry.h"
#include "api/providers/openai_provider.h"
#include "api/types.h"
#include "common/image_utils.h"
#include "mcp/mcp_tool.h"
#include "tools/file_tools.h"

#include <doctest/doctest.h>

#include <dripcore/scheduler.h>
#include <dripcore/task.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace
{
  fs::path test_dir()
  {
    return fs::temp_directory_path() / "mistral-vision-test";
  }

  // Writes `bytes` to test_dir()/name and returns the path.
  std::string write_file(const std::string& name, const std::string& bytes)
  {
    const fs::path dir = test_dir();
    fs::create_directories(dir);
    const fs::path path = dir / name;
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return path.string();
  }

  // A minimal valid-looking PNG header plus payload (content is not
  // validated, only the extension and size).
  std::string fake_png()
  {
    return std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, 'x');
  }

  mistral::api::message_content image_block(const std::string& url, const std::string& ref = {})
  {
    mistral::api::message_content mc;
    mc.type = "image_url";
    mc.image_url = url;
    if (!ref.empty())
      mc.image_ref = ref;
    return mc;
  }

  mistral::api::message_content text_block(const std::string& text)
  {
    mistral::api::message_content mc;
    mc.type = "text";
    mc.content = text;
    return mc;
  }
} // namespace

TEST_CASE("image_utils: base64 round-trip")
{
  using namespace mistral::utils;
  CHECK(base64_encode(std::string("hello")) == "aGVsbG8=");
  CHECK(base64_encode(std::string("hi")) == "aGk=");
  CHECK(base64_encode(std::string("h")) == "aA==");
  const std::string binary = std::string("\x00\x01\x02\xff\xfe", 5);
  auto decoded = base64_decode(base64_encode(binary));
  REQUIRE(decoded.has_value());
  CHECK(*decoded == binary);
  CHECK(!base64_decode("!!!not-base64!!!").has_value());
}

TEST_CASE("image_utils: mime type from extension")
{
  using namespace mistral::utils;
  CHECK(mime_type_from_extension("a.png") == "image/png");
  CHECK(mime_type_from_extension("a.JPG") == "image/jpeg");
  CHECK(mime_type_from_extension("a.jpeg") == "image/jpeg");
  CHECK(mime_type_from_extension("a.webp") == "image/webp");
  CHECK(mime_type_from_extension("a.gif") == "image/gif");
  CHECK(!mime_type_from_extension("a.txt").has_value());
  CHECK(!mime_type_from_extension("noext").has_value());
  CHECK(is_image_path("x.png"));
  CHECK(!is_image_path("x.txt"));
}

TEST_CASE("image_utils: load_image_data_url")
{
  using namespace mistral::utils;
  const auto path = write_file("shot.png", fake_png());
  auto url = load_image_data_url(path);
  REQUIRE(url.has_value());
  CHECK(url->starts_with("data:image/png;base64,"));
  CHECK(base64_decode(url->substr(std::string("data:image/png;base64,").size())) == fake_png());

  // Non-image extension and over-cap reads fail.
  const auto txt = write_file("note.txt", "hello");
  CHECK(!load_image_data_url(txt).has_value());
  CHECK(!load_image_data_url(path, 4).has_value());
  CHECK(!load_image_data_url(test_dir() / "missing.png").has_value());
}

TEST_CASE("types: image_url wire serialization")
{
  using namespace mistral::api;
  message m;
  m.role = "user";
  m.content = {text_block("what is this?"), image_block("data:image/png;base64,AAAA")};

  auto j = message_to_json(m, true);
  REQUIRE(j["content"].is_array());
  REQUIRE(j["content"].size() == 2);
  CHECK(j["content"][0]["type"] == "text");
  CHECK(j["content"][1]["type"] == "image_url");
  // Object form for provider-agnostic behavior.
  CHECK(j["content"][1]["image_url"]["url"] == "data:image/png;base64,AAAA");

  // Round-trip.
  auto m2 = message_from_json(j);
  REQUIRE(m2.content.size() == 2);
  CHECK(m2.content[1].type == "image_url");
  CHECK(*m2.content[1].image_url == "data:image/png;base64,AAAA");

  // String form of image_url is also accepted on parse.
  json j2 = json::parse(R"({"role":"user","content":[{"type":"image_url","image_url":"data:image/gif;base64,BB"}]})");
  auto m3 = message_from_json(j2);
  CHECK(*m3.content[0].image_url == "data:image/gif;base64,BB");

  // A lone text block still collapses to a plain string.
  message single;
  single.role = "user";
  single.content = {text_block("hi")};
  CHECK(message_to_json(single, true)["content"] == "hi");

  // Tool messages keep image blocks in the Mistral serializer.
  message tool;
  tool.role = "tool";
  tool.name = "read";
  tool.tool_call_id = "c1";
  tool.content = {text_block("ok"), image_block("data:image/png;base64,AAAA")};
  auto tj = message_to_json(tool, true);
  REQUIRE(tj["content"].is_array());
  CHECK(tj["content"][1]["type"] == "image_url");
}

TEST_CASE("types: stored form keeps a reference, never the data URL")
{
  using namespace mistral::api;
  message m;
  m.role = "user";
  m.content = {text_block("look"), image_block("data:image/png;base64,AAAA", "/tmp/shot.png")};

  auto stored = message_to_json_stored(m);
  const auto dumped = stored.dump();
  CHECK(dumped.find("AAAA") == std::string::npos);
  REQUIRE(stored["content"].is_array());
  CHECK(stored["content"][1]["type"] == "image_url");
  CHECK(stored["content"][1]["image_ref"] == "/tmp/shot.png");
  CHECK(!stored["content"][1].contains("image_url"));

  // Round-trip: from_json reads image_ref.
  auto m2 = message_from_json(stored);
  CHECK(m2.content[1].type == "image_url");
  CHECK(*m2.content[1].image_ref == "/tmp/shot.png");
  CHECK(!m2.content[1].image_url);

  // Tool-produced image without a ref: the resolver supplies one.
  message tool;
  tool.role = "tool";
  tool.name = "screenshot";
  tool.tool_call_id = "c1";
  tool.content = {text_block("done"), image_block("data:image/png;base64,AAAA")};
  auto stored2 = message_to_json_stored(tool, [](const message_content&) { return std::string("chat_x_assets/img_0.png"); });
  CHECK(stored2["content"][1]["image_ref"] == "chat_x_assets/img_0.png");
  CHECK(stored2.dump().find("AAAA") == std::string::npos);

  // No ref available: block is dropped, not embedded; the remaining single
  // text block collapses to a plain string like message_to_json does.
  auto stored3 = message_to_json_stored(tool);
  CHECK(stored3["content"] == "done");
  CHECK(stored3.dump().find("AAAA") == std::string::npos);
}

TEST_CASE("types: openai-compatible serializer keeps user images, drops tool images")
{
  using namespace mistral::api;
  message user;
  user.role = "user";
  user.content = {text_block("look"), image_block("data:image/png;base64,AAAA")};
  auto uj = message_to_json_openai_compatible(user);
  REQUIRE(uj["content"].is_array());
  CHECK(uj["content"][1]["type"] == "image_url");
  CHECK(uj["content"][1]["image_url"]["url"] == "data:image/png;base64,AAAA");

  message tool;
  tool.role = "tool";
  tool.name = "read";
  tool.tool_call_id = "c1";
  tool.content = {text_block("result"), image_block("data:image/png;base64,AAAA")};
  auto tj = message_to_json_openai_compatible(tool);
  // Image dropped from the tool message; content remains a string.
  CHECK(tj["content"] == "result");
}

TEST_CASE("openai provider: tool-message images relocate to a synthetic user message")
{
  using namespace mistral::api;
  openai_provider provider;

  message user;
  user.role = "user";
  user.content = {text_block("take a screenshot")};
  message assistant;
  assistant.role = "assistant";
  assistant.content = {text_block("")};
  assistant.tool_calls = std::vector<tool_call>{{.id = "c1", .type = "function", .function = {.name = "browser_take_screenshot", .arguments = "{}"}}};
  message tool;
  tool.role = "tool";
  tool.name = "browser_take_screenshot";
  tool.tool_call_id = "c1";
  tool.content = {text_block("screenshot taken"), image_block("data:image/png;base64,AAAA")};

  auto body = json::parse(provider.build_chat_request(
    "some-model", {user, assistant, tool}, json::array(), true, std::nullopt, sampling_params{}
  ));
  const auto& msgs = body["messages"];
  REQUIRE(msgs.size() == 4);
  CHECK(msgs[2]["role"] == "tool");
  CHECK(msgs[2]["content"] == "screenshot taken");
  // Synthetic user message right after the tool message carries the image.
  CHECK(msgs[3]["role"] == "user");
  bool found_image = false;
  for (const auto& block : msgs[3]["content"])
  {
    if (block["type"] == "image_url")
    {
      found_image = true;
      CHECK(block["image_url"]["url"] == "data:image/png;base64,AAAA");
    }
  }
  CHECK(found_image);
}

TEST_CASE("vision capability classification")
{
  using namespace mistral::agent;
  model_config cfg;
  cfg.provider = "mistral";

  // Heuristic: Mistral vision families.
  CHECK(classify_model_vision(cfg, "mistral-large-4") == vision_support::supported);
  CHECK(classify_model_vision(cfg, "mistral-small-latest") == vision_support::supported);
  CHECK(classify_model_vision(cfg, "pixtral-large-latest") == vision_support::supported);
  CHECK(classify_model_vision(cfg, "ministral-8b-2512") == vision_support::supported);
  // Non-matching mistral-provider id: unknown (permissive).
  CHECK(classify_model_vision(cfg, "zai-glm-5-3") == vision_support::unknown);

  // Per-id override marks glm-5.3 as known non-vision.
  cfg.model_capabilities["zai-glm-5-3"] = {};
  CHECK(classify_model_vision(cfg, "zai-glm-5-3") == vision_support::unsupported);
  CHECK(classify_model_vision(cfg, "mistral-large-4") == vision_support::supported);

  // Entry-level capabilities apply to all ids.
  model_config cfg2;
  cfg2.provider = "mistral";
  cfg2.capabilities = std::vector<std::string>{};
  CHECK(classify_model_vision(cfg2, "mistral-large-4") == vision_support::unsupported);
  cfg2.capabilities = std::vector<std::string>{"vision"};
  CHECK(classify_model_vision(cfg2, "anything") == vision_support::supported);

  // Non-Mistral provider without config: unknown.
  model_config cfg3;
  cfg3.provider = "greenpt";
  CHECK(classify_model_vision(cfg3, "glm-5.3") == vision_support::unknown);
}

TEST_CASE("at_mentions: image paths attach, everything else passes through")
{
  using namespace mistral::agent;
  const auto png = write_file("mention.png", fake_png());
  const auto txt = write_file("notes.txt", "hello");

  // Image mention attaches and is replaced in the text.
  auto r = parse_at_mentions("what is in this? @" + png);
  REQUIRE(r.images.size() == 1);
  CHECK(r.images[0].type == "image_url");
  REQUIRE(r.images[0].image_url);
  CHECK(r.images[0].image_url->starts_with("data:image/png;base64,"));
  REQUIRE(r.images[0].image_ref);
  CHECK(fs::path(*r.images[0].image_ref).is_absolute());
  CHECK(r.text.find("[image: ") != std::string::npos);
  CHECK(r.text.find('@') == std::string::npos);

  // Non-image existing file, email, escaped @, and missing path pass through.
  auto r2 = parse_at_mentions("see @" + txt + " and mail me a@b.com, \\@literal, @missing.png");
  CHECK(r2.images.empty());
  CHECK(r2.text == "see @" + txt + " and mail me a@b.com, @literal, @missing.png");

  // Multiple images in one message.
  const auto png2 = write_file("mention2.png", fake_png());
  auto r3 = parse_at_mentions("@" + png + " vs @" + png2);
  CHECK(r3.images.size() == 2);
}

TEST_CASE("mcp_tool: image items extracted, caps respected, cap spares images")
{
  using namespace mistral::mcp;
  using mistral::api::json;

  json result = json::parse(R"({
    "content": [
      {"type": "text", "text": "screenshot follows"},
      {"type": "image", "data": "QUJD", "mimeType": "image/png"},
      {"type": "image", "data": "REVG", "mimeType": "image/jpeg"}
    ],
    "isError": false
  })");
  auto out = extract_image_items(std::move(result));
  REQUIRE(out.contains("images"));
  CHECK(out["images"].size() == 2);
  CHECK(out["images"][0]["mimeType"] == "image/png");
  CHECK(out["images"][0]["data"] == "QUJD");
  // Text items remain in content.
  REQUIRE(out["content"].size() == 1);
  CHECK(out["content"][0]["text"] == "screenshot follows");

  // Over the per-result image cap: excess dropped with a note.
  json many = json::parse(R"({"content": []})");
  for (int i = 0; i < 6; ++i)
    many["content"].push_back(json{{"type", "image"}, {"data", "QQ=="}, {"mimeType", "image/png"}});
  auto out2 = extract_image_items(std::move(many));
  CHECK(out2["images"].size() == k_max_images_per_result);
  bool note = false;
  for (const auto& item : out2["content"])
    if (item.value("type", "") == "text" && item["text"].get<std::string>().find("dropped") != std::string::npos)
      note = true;
  CHECK(note);

  // cap_result_size truncates text but never the images.
  json big = json::parse(R"({"content": [{"type": "text", "text": "x"}], "images": [{"mimeType": "image/png", "data": "QUJD"}]})");
  big["content"][0]["text"] = std::string(k_max_result_bytes + 100, 'x');
  auto capped = cap_result_size(std::move(big));
  REQUIRE(capped.contains("images"));
  CHECK(capped["images"][0]["data"] == "QUJD");
  CHECK(capped["content"][0]["text"].get<std::string>().find("truncated") != std::string::npos);
}

TEST_CASE("conversation: save stores image refs + sidecar assets, load re-resolves")
{
  using namespace mistral::agent;
  using namespace mistral::api;

  const auto png = write_file("chatimg.png", fake_png());
  const std::string data_url = *mistral::utils::load_image_data_url(png);

  const fs::path base = test_dir() / "chatsession";
  std::error_code ec;
  fs::remove_all(base, ec);

  conversation chat;
  chat.add_user_message(std::vector<message_content>{text_block("look at this"), image_block(data_url, png)});
  // Tool-produced image: data URL only, no ref.
  chat.add_tool_result("browser_take_screenshot", "c1", std::vector<message_content>{text_block("shot"), image_block(data_url)});

  chat.save(base.string(), "sess1");
  const fs::path chat_file = base / "chats" / "chat_sess1.json";
  REQUIRE(fs::exists(chat_file));
  const std::string raw = [&] { std::ifstream in(chat_file); std::ostringstream ss; ss << in.rdbuf(); return ss.str(); }();
  // No base64 payload in the chat file.
  const auto b64 = mistral::utils::base64_encode(fake_png());
  CHECK(raw.find(b64) == std::string::npos);
  CHECK(raw.find("image_ref") != std::string::npos);
  // Sidecar asset written for the tool image.
  CHECK(fs::exists(base / "chats" / "chat_sess1_assets" / "img_0.png"));

  conversation loaded;
  CHECK(loaded.load(chat_file.string()) == 2);
  CHECK(loaded.load_warnings().empty());
  const auto& user_msg = loaded.messages()[0];
  REQUIRE(user_msg.content.size() == 2);
  CHECK(user_msg.content[1].type == "image_url");
  REQUIRE(user_msg.content[1].image_url);
  CHECK(*user_msg.content[1].image_url == data_url);
  const auto& tool_msg = loaded.messages()[1];
  REQUIRE(tool_msg.content.size() == 2);
  CHECK(tool_msg.content[1].type == "image_url");
  CHECK(tool_msg.content[1].image_url);

  // A missing referenced file drops the block with a warning.
  fs::remove(png);
  conversation loaded2;
  loaded2.load(chat_file.string());
  CHECK(loaded2.messages()[0].content.size() == 1); // image dropped
  CHECK(loaded2.load_warnings().size() == 1);
  // Tool image survives via the sidecar asset.
  CHECK(loaded2.messages()[1].content.size() == 2);
}

TEST_CASE("file_tools: read refuses binary, returns image block for images")
{
  using namespace mistral::tools;
  namespace ma = mistral::api;

  class read_task : public dripcore::task
  {
  public:
    read_task(file_tools& tools, std::string path, int from, int to, json& out)
      : tools_(tools), path_(std::move(path)), from_(from), to_(to), out_(out)
    {
    }
    dripcore::awaitable<> body() override
    {
      out_ = co_await tools_.read_file(path_, from_, to_);
      co_return;
    }

  private:
    file_tools& tools_;
    std::string path_;
    int from_, to_;
    json& out_;
  };
  auto run_read = [](file_tools& tools, const std::string& path, int from = 0, int to = 0) {
    json result;
    dripcore::scheduler scheduler;
    scheduler.spawn<read_task>(tools, path, from, to, result);
    scheduler.run();
    return result;
  };

  file_tools tools;

  // Binary non-image file: explicit refusal, no content.
  const auto bin = write_file("blob.bin", std::string("\x00\x01\x02\x03\xff", 5));
  auto rb = run_read(tools, bin);
  CHECK(rb.contains("error"));
  CHECK(rb["error"].get<std::string>().find("binary") != std::string::npos);
  CHECK(!rb.contains("content"));

  // Image file: images array with mime + base64, no text content.
  const auto png = write_file("readme.png", fake_png());
  auto ri = run_read(tools, png);
  CHECK(!ri.contains("error"));
  REQUIRE(ri.contains("images"));
  CHECK(ri["images"][0]["mimeType"] == "image/png");
  CHECK(ri["images"][0]["data"] == mistral::utils::base64_encode(fake_png()));
  CHECK(ri["mime_type"] == "image/png");

  // Line ranges on an image are rejected.
  auto rl = run_read(tools, png, 1, 10);
  CHECK(rl.contains("error"));

  // Text file still reads as text.
  const auto txt = write_file("plain.txt", "line one\nline two\n");
  auto rt = run_read(tools, txt);
  CHECK(!rt.contains("error"));
  CHECK(rt["content"].get<std::string>().find("line one") != std::string::npos);
}
