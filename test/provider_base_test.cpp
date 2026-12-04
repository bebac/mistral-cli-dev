#include "api/providers/mistral_provider.h"
#include "doctest/doctest.h"

namespace mistral::api::test
{
  TEST_SUITE_BEGIN("provider_base_parse_stream_delta");

  TEST_CASE("finish_reason error chunk carries the choice-level error message")
  {
    mistral_provider p;
    auto j = json::parse(R"({
      "id": "cmpl-1",
      "choices": [{
        "index": 0,
        "delta": {"role": "assistant", "content": ""},
        "finish_reason": "error",
        "error": {"message": "Internal server error", "type": "server_error", "code": 500}
      }]
    })");
    auto d = p.parse_stream_delta(j);
    CHECK(d.finish_reason == "error");
    REQUIRE(d.error.has_value());
    CHECK(*d.error == "Internal server error");
  }

  TEST_CASE("top-level error object is used when the choice has none")
  {
    mistral_provider p;
    auto j = json::parse(R"({
      "choices": [{"index": 0, "delta": {}, "finish_reason": "error"}],
      "error": {"message": "overloaded"}
    })");
    auto d = p.parse_stream_delta(j);
    CHECK(d.finish_reason == "error");
    REQUIRE(d.error.has_value());
    CHECK(*d.error == "overloaded");
  }

  TEST_CASE("choice-level error wins over a top-level error object")
  {
    mistral_provider p;
    auto j = json::parse(R"({
      "choices": [{
        "index": 0,
        "delta": {},
        "finish_reason": "error",
        "error": {"message": "choice detail"}
      }],
      "error": {"message": "top level"}
    })");
    auto d = p.parse_stream_delta(j);
    REQUIRE(d.error.has_value());
    CHECK(*d.error == "choice detail");
  }

  TEST_CASE("normal stop chunk has no error detail")
  {
    mistral_provider p;
    auto j = json::parse(R"({
      "choices": [{"index": 0, "delta": {"content": "hi"}, "finish_reason": "stop"}]
    })");
    auto d = p.parse_stream_delta(j);
    CHECK(d.finish_reason == "stop");
    CHECK(!d.error.has_value());
  }

  TEST_CASE("error object without a message yields no detail")
  {
    mistral_provider p;
    auto j = json::parse(R"({
      "choices": [{"index": 0, "delta": {}, "finish_reason": "error", "error": {"type": "server_error"}}]
    })");
    auto d = p.parse_stream_delta(j);
    CHECK(d.finish_reason == "error");
    CHECK(!d.error.has_value());
  }

  TEST_SUITE_END;
} // namespace mistral::api::test
