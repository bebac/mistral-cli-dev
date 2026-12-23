#include "mcp/mcp_tool.h"
#include "mcp/strict_schema.h"

#include <doctest/doctest.h>

#include <dripcore/scheduler.h>
#include <dripcore/task.h>

#include <memory>
#include <string>

namespace
{
  using json = mistral::mcp::json;

  // Minimal client that records the arguments of the last tools/call.
  class recording_client : public mistral::mcp::mcp_client_interface
  {
  public:
    dripcore::awaitable<bool> initialize() override
    {
      co_return true;
    }

    dripcore::awaitable<json> list_tools() override
    {
      co_return json::object();
    }

    dripcore::awaitable<json> call_tool(const std::string& name, const json& args) override
    {
      last_name = name;
      last_args = args;
      co_return json{{"content", json::array()}};
    }

    bool initialized() const override
    {
      return true;
    }

    const std::string& instructions() const override
    {
      return empty_;
    }

    std::string last_name;
    json last_args;

  private:
    std::string empty_;
  };

  // Run mcp_tool::execute() to completion.
  void run_execute(mistral::mcp::mcp_tool& tool, const json& args)
  {
    class execute_task : public dripcore::task
    {
    public:
      execute_task(mistral::mcp::mcp_tool& tool, json args) : tool_(tool), args_(std::move(args))
      {
      }

      dripcore::awaitable<> body() override
      {
        co_await tool_.execute(args_);
        co_return;
      }

    private:
      mistral::mcp::mcp_tool& tool_;
      json args_;
    };

    dripcore::scheduler scheduler;
    scheduler.spawn<execute_task>(tool, args);
    scheduler.run();
  }
} // namespace

TEST_CASE("strict schema: probe-like schema is normalized")
{
  // Mirrors probe's search_code inputSchema.
  json schema = {
    {"type", "object"},
    {"properties",
     {
       {"path", {{"type", "string"}, {"description", "Absolute path"}}},
       {"query", {{"type", "string"}, {"description", "Query"}}},
       {"exact", {{"type", "boolean"}, {"default", false}}},
       {"session", {{"type", "string"}, {"description", "Session id"}}},
       {"nextPage", {{"type", "boolean"}}}
     }},
    {"required", json::array({"path", "query"})}
  };

  auto normalized = mistral::mcp::normalize_strict_schema(schema);
  REQUIRE(normalized.has_value());

  CHECK((*normalized)["additionalProperties"] == false);
  CHECK((*normalized)["required"] == json::array({"path", "query", "exact", "session", "nextPage"}));

  // Required properties keep their schema.
  CHECK((*normalized)["properties"]["path"]["type"] == "string");

  // Optional properties become nullable, keeping description/default at
  // the property level.
  const auto& exact = (*normalized)["properties"]["exact"];
  CHECK(exact["default"] == false);
  REQUIRE(exact.contains("anyOf"));
  CHECK(exact["anyOf"][0]["type"] == "boolean");
  CHECK(exact["anyOf"][1]["type"] == "null");

  const auto& session = (*normalized)["properties"]["session"];
  CHECK(session["description"] == "Session id");
  CHECK(session["anyOf"][0]["type"] == "string");
  CHECK(session["anyOf"][1]["type"] == "null");
}

TEST_CASE("strict schema: oneOf becomes anyOf and annotations are dropped")
{
  json schema = {
    {"type", "object"},
    {"$schema", "http://json-schema.org/draft-07/schema#"},
    {"properties",
     {
       {"paths",
        {{"oneOf", json::array({{{"type", "string"}}, {{"type", "array"}, {"items", {{"type", "string"}}}}})},
         {"description", "Path or paths"}}},
       {"context", {{"type", "number"}, {"minimum", 0}, {"default", 0}}}
     }},
    {"required", json::array({"paths"})}
  };

  auto normalized = mistral::mcp::normalize_strict_schema(schema);
  REQUIRE(normalized.has_value());

  CHECK((*normalized).contains("$schema") == false);

  const auto& paths = (*normalized)["properties"]["paths"];
  CHECK(paths.contains("oneOf") == false);
  REQUIRE(paths.contains("anyOf"));
  CHECK(paths["anyOf"].size() == 2);
  CHECK(paths["anyOf"][0]["type"] == "string");
  CHECK(paths["anyOf"][1]["type"] == "array");

  // Optional numeric property: constraint stripped, made nullable.
  const auto& context = (*normalized)["properties"]["context"];
  CHECK(context["anyOf"][0].contains("minimum") == false);
  CHECK(context["anyOf"][0]["type"] == "number");
  CHECK(context["anyOf"][1]["type"] == "null");
}

TEST_CASE("strict schema: nested objects and arrays are normalized")
{
  json schema = {
    {"type", "object"},
    {"properties",
     {
       {"config",
        {{"type", "object"},
         {"properties", {{"name", {{"type", "string"}}}, {"retries", {{"type", "integer"}}}}},
         {"required", json::array({"name"})}}},
       {"items",
        {{"type", "array"},
         {"items",
          {{"type", "object"},
           {"properties", {{"id", {{"type", "string"}}}}},
           {"required", json::array({"id"})}}}}}
     }},
    {"required", json::array({"config", "items"})}
  };

  auto normalized = mistral::mcp::normalize_strict_schema(schema);
  REQUIRE(normalized.has_value());

  const auto& config = (*normalized)["properties"]["config"];
  CHECK(config["additionalProperties"] == false);
  CHECK(config["required"] == json::array({"name", "retries"}));
  CHECK(config["properties"]["retries"]["anyOf"][1]["type"] == "null");

  const auto& items = (*normalized)["properties"]["items"]["items"];
  CHECK(items["additionalProperties"] == false);
  CHECK(items["required"] == json::array({"id"}));
}

TEST_CASE("strict schema: zero-argument tool is normalized")
{
  // Mirrors compiler-explorer's list_languages inputSchema: an
  // explicitly empty "properties" object, not a free-form object.
  json schema = {{"type", "object"}, {"properties", json::object()}};

  auto normalized = mistral::mcp::normalize_strict_schema(schema);
  REQUIRE(normalized.has_value());
  CHECK((*normalized)["additionalProperties"] == false);
  CHECK((*normalized)["properties"] == json::object());
  CHECK((*normalized)["required"] == json::array());
}

TEST_CASE("strict schema: compiler-explorer compile schema is normalized")
{
  // Trimmed from the live compiler-explorer MCP tools/list output.
  json schema = {
    {"$schema", "http://json-schema.org/draft-07/schema#"},
    {"type", "object"},
    {"properties",
     {
       {"source", {{"type", "string"}, {"description", "Source code to compile"}}},
       {"language", {{"type", "string"}, {"description", "Language ID"}}},
       {"filters",
        {{"description", "Output filters"},
         {"type", "object"},
         {"properties",
          {{"intel", {{"description", "Use Intel assembly syntax"}, {"type", "boolean"}}},
           {"binary", {{"type", "boolean"}}}}}}},
       {"libraries",
        {{"description", "Libraries to link."},
         {"type", "array"},
         {"items",
          {{"type", "object"},
           {"properties",
            {{"id", {{"type", "string"}}},
             {"version", {{"type", "string"}}},
             {"buildType", {{"type", "string"}, {"enum", json::array({"Debug", "Release"})}}}}},
           {"required", json::array({"id", "version"})}}}}},
       {"maxAsmLines", {{"type", "integer"}, {"exclusiveMinimum", 0}, {"maximum", 9007199254740991}}}
     }},
    {"required", json::array({"source", "language"})}
  };

  auto normalized = mistral::mcp::normalize_strict_schema(schema);
  REQUIRE(normalized.has_value());
  CHECK((*normalized).contains("$schema") == false);
  CHECK(
    (*normalized)["required"] == json::array({"source", "language", "filters", "libraries", "maxAsmLines"})
  );

  // Optional object becomes nullable at the property level, with its own
  // optional properties nullable inside; description stays outside.
  const auto& filters = (*normalized)["properties"]["filters"];
  CHECK(filters["description"] == "Output filters");
  CHECK(filters["anyOf"][1]["type"] == "null");
  const auto& filters_object = filters["anyOf"][0];
  CHECK(filters_object["additionalProperties"] == false);
  CHECK(filters_object["required"] == json::array({"intel", "binary"}));
  CHECK(filters_object["properties"]["intel"]["anyOf"][1]["type"] == "null");

  // Array items object is strict; enum survives, constraints are dropped.
  const auto& items = (*normalized)["properties"]["libraries"]["anyOf"][0]["items"];
  CHECK(items["additionalProperties"] == false);
  CHECK(items["required"] == json::array({"id", "version", "buildType"}));
  CHECK(items["properties"]["buildType"]["anyOf"][0]["enum"] == json::array({"Debug", "Release"}));

  // Numeric constraints are dropped.
  const auto& max_asm = (*normalized)["properties"]["maxAsmLines"]["anyOf"][0];
  CHECK(max_asm["type"] == "integer");
  CHECK(max_asm.contains("exclusiveMinimum") == false);
  CHECK(max_asm.contains("maximum") == false);
}

TEST_CASE("strict schema: non-normalizable schemas are rejected")
{
  // $ref
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"a", {{"$ref", "#/$defs/a"}}}}},
       {"required", json::array({"a"})}}
    )
      .has_value()
  );

  // free-form object (no properties)
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"data", {{"type", "object"}}}}},
       {"required", json::array({"data"})}}
    )
      .has_value()
  );

  // additionalProperties: true
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"a", {{"type", "string"}}}}},
       {"additionalProperties", true}}
    )
      .has_value()
  );

  // allOf
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"a", {{"allOf", json::array({{{"type", "string"}}})}}}}},
       {"required", json::array({"a"})}}
    )
      .has_value()
  );

  // unknown keyword
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"a", {{"type", "string"}, {"x-custom", 1}}}}},
       {"required", json::array({"a"})}}
    )
      .has_value()
  );

  // required names a property that is not declared
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"a", {{"type", "string"}}}}},
       {"required", json::array({"b"})}}
    )
      .has_value()
  );

  // type array
  CHECK_FALSE(
    mistral::mcp::normalize_strict_schema(
      {{"type", "object"},
       {"properties", {{"a", {{"type", json::array({"string", "null"})}}}}},
       {"required", json::array({"a"})}}
    )
      .has_value()
  );
}

TEST_CASE("strict schema: synthetic nulls are stripped before the call")
{
  json schema = {
    {"type", "object"},
    {"properties",
     {
       {"path", {{"type", "string"}}},
       {"session", {{"type", "string"}}},
       {"note", {{"anyOf", json::array({{{"type", "string"}}, {{"type", "null"}}})}}},
       {"config",
        {{"type", "object"},
         {"properties", {{"name", {{"type", "string"}}}, {"retries", {{"type", "integer"}}}}}}},
       {"items",
        {{"type", "array"},
         {"items",
          {{"type", "object"},
           {"properties", {{"id", {{"type", "string"}}}, {"tag", {{"type", "string"}}}}}}}}}
     }},
    {"required", json::array({"path"})}
  };

  json args = {
    {"path", "/repo"},
    {"session", nullptr}, // synthetic null -> dropped
    {"note", nullptr},    // genuinely nullable -> kept
    {"config", {{"name", "x"}, {"retries", nullptr}}},
    {"items", json::array({{{"id", "a"}, {"tag", nullptr}}})}
  };

  json stripped = mistral::mcp::strip_synthetic_nulls(args, schema);

  CHECK(stripped["path"] == "/repo");
  CHECK(stripped.contains("session") == false);
  CHECK(stripped.contains("note"));
  CHECK(stripped["note"].is_null());
  CHECK(stripped["config"].contains("retries") == false);
  CHECK(stripped["config"]["name"] == "x");
  CHECK(stripped["items"][0].contains("tag") == false);
  CHECK(stripped["items"][0]["id"] == "a");
}

TEST_CASE("mcp_tool: strict schema is used when the remote schema is normalizable")
{
  json schema = {
    {"type", "object"},
    {"properties", {{"path", {{"type", "string"}}}, {"session", {{"type", "string"}}}}},
    {"required", json::array({"path"})}
  };

  auto client = std::make_shared<recording_client>();
  mistral::mcp::mcp_tool tool(client, "search_code", "Search", schema);

  CHECK(tool.supports_strict() == true);

  // Non-strict: verbatim passthrough.
  auto plain = tool.get_schema("search_code", false);
  CHECK(plain["function"].contains("strict") == false);
  CHECK(plain["function"]["parameters"] == schema);

  // Strict: normalized schema with "strict": true.
  auto strict = tool.get_schema("search_code", true);
  CHECK(strict["function"]["strict"] == true);
  CHECK(strict["function"]["parameters"]["additionalProperties"] == false);
  CHECK(strict["function"]["parameters"]["required"] == json::array({"path", "session"}));
  CHECK(strict["function"]["parameters"]["properties"]["session"]["anyOf"][1]["type"] == "null");

  // Strict-mode nulls are stripped before the call reaches the server.
  run_execute(tool, {{"path", "/repo"}, {"session", nullptr}});
  CHECK(client->last_args == json{{"path", "/repo"}});
}

TEST_CASE("mcp_tool: non-normalizable schema stays non-strict")
{
  // Free-form object: strict mode cannot express it.
  json schema = {
    {"type", "object"},
    {"properties", {{"data", {{"type", "object"}}}}},
    {"required", json::array({"data"})}
  };

  auto client = std::make_shared<recording_client>();
  mistral::mcp::mcp_tool tool(client, "store", "Store data", schema);

  CHECK(tool.supports_strict() == false);

  auto s = tool.get_schema("store", true);
  CHECK(s["function"].contains("strict") == false);
  CHECK(s["function"]["parameters"] == schema);
}
