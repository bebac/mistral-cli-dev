#ifndef MISTRAL_MCP_STRICT_SCHEMA_H
#define MISTRAL_MCP_STRICT_SCHEMA_H

#include "mcp/mcp_client_interface.h"

#include <optional>
#include <string>
#include <string_view>

namespace mistral::mcp
{
  // ---- Strict-mode schema handling for MCP tools ----
  //
  // OpenAI-style strict mode requires every object schema to set
  // "additionalProperties": false and to list every property in
  // "required". Optional properties are expressed as nullable
  // (anyOf: [<schema>, {"type": "null"}]); the model must then send
  // every property, using null for the ones it does not set, and
  // strip_synthetic_nulls() drops those nulls before the call reaches
  // the MCP server, so the server sees the same arguments as in
  // non-strict mode.
  //
  // normalize_strict_schema() returns nullopt when the remote schema
  // uses a construct that cannot be normalized safely. The tool then
  // stays non-strict; because providers reject requests that mix strict
  // and non-strict tools, the whole request falls back to non-strict
  // (see tool_registry::get_schema).

  namespace detail
  {
    // Annotation and validation-constraint keywords: they carry nothing
    // the model needs for constrained decoding, and strict-mode
    // providers may reject them, so they are dropped.
    inline bool is_stripped_keyword(std::string_view key)
    {
      static constexpr std::string_view keys[] = {
        "$schema", "$id", "$comment", "title", "examples", "example", "format", "pattern",
        "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf",
        "minLength", "maxLength", "minItems", "maxItems", "uniqueItems", "minProperties",
        "maxProperties", "deprecated", "readOnly", "writeOnly", "contentEncoding",
        "contentMediaType"
      };
      for (std::string_view k : keys)
      {
        if (k == key)
          return true;
      }
      return false;
    }

    // Keywords the strict-mode subset supports.
    inline bool is_supported_keyword(std::string_view key)
    {
      return key == "type" || key == "properties" || key == "required" || key == "items" ||
             key == "enum" || key == "anyOf" || key == "description" || key == "default" ||
             key == "additionalProperties";
    }

    // True when the schema explicitly allows a null value.
    inline bool schema_allows_null(const json& schema)
    {
      if (!schema.is_object())
        return false;
      if (schema.contains("type"))
      {
        const auto& type = schema["type"];
        if (type.is_string())
          return type.get<std::string>() == "null";
        if (type.is_array())
        {
          for (const auto& entry : type)
          {
            if (entry.is_string() && entry.get<std::string>() == "null")
              return true;
          }
        }
      }
      for (const char* key : {"anyOf", "oneOf"})
      {
        if (schema.contains(key) && schema[key].is_array())
        {
          for (const auto& branch : schema[key])
          {
            if (schema_allows_null(branch))
              return true;
          }
        }
      }
      if (schema.contains("enum") && schema["enum"].is_array())
      {
        for (const auto& value : schema["enum"])
        {
          if (value.is_null())
            return true;
        }
      }
      return false;
    }

    // Infer a single type when all enum values agree on one.
    inline std::optional<std::string> infer_enum_type(const json& values)
    {
      std::optional<std::string> type;
      for (const auto& value : values)
      {
        std::string current;
        if (value.is_string())
          current = "string";
        else if (value.is_boolean())
          current = "boolean";
        else if (value.is_number())
          current = "number";
        else if (value.is_null())
          current = "null";
        else
          return std::nullopt;
        if (!type)
          type = current;
        else if (*type != current)
          return std::nullopt;
      }
      return type;
    }

    // Wrap a property schema so that it also accepts null, keeping the
    // description/default at the property level.
    inline json make_nullable(json prop)
    {
      if (schema_allows_null(prop))
        return prop;

      json wrapper = json::object();
      for (const char* key : {"description", "default"})
      {
        if (prop.contains(key))
        {
          wrapper[key] = prop[key];
          prop.erase(key);
        }
      }
      wrapper["anyOf"] = json::array({std::move(prop), json{{"type", "null"}}});
      return wrapper;
    }

    inline bool normalize_strict_node(json& node);

    inline bool normalize_strict_object(json& node)
    {
      if (node.contains("type") && node["type"] != "object")
        return false;
      // A free-form object (no declared properties) cannot be expressed
      // in strict mode: additionalProperties must be false, which would
      // forbid every key. An explicitly empty "properties" object is a
      // zero-argument tool (e.g. compiler-explorer's list_languages) and
      // normalizes fine: properties {}, required [], additionalProperties
      // false, i.e. "only the empty object is accepted".
      if (!node.contains("properties") || !node["properties"].is_object())
        return false;
      if (node.contains("additionalProperties") && node["additionalProperties"] != false)
        return false;

      json original_required = node.contains("required") ? node["required"] : json::array();
      if (!original_required.is_array())
        return false;

      json properties = json::object();
      json required = json::array();
      for (auto& [name, prop] : node["properties"].items())
      {
        json normalized = prop;
        if (!normalize_strict_node(normalized))
          return false;
        properties[name] = std::move(normalized);
        required.push_back(name);
      }

      // Every "required" entry must name a declared property.
      for (const auto& name : original_required)
      {
        if (!name.is_string() || !properties.contains(name.get<std::string>()))
          return false;
      }

      // Strict mode requires every property; originally-optional ones
      // become nullable so the model can still say "not provided".
      for (auto& [name, prop] : properties.items())
      {
        bool was_required = false;
        for (const auto& entry : original_required)
        {
          if (entry == name)
          {
            was_required = true;
            break;
          }
        }
        if (!was_required)
          prop = make_nullable(std::move(prop));
      }

      node["type"] = "object";
      node["properties"] = std::move(properties);
      node["required"] = std::move(required);
      node["additionalProperties"] = false;
      return true;
    }

    inline bool normalize_strict_node(json& node)
    {
      if (!node.is_object())
        return false;

      // oneOf is not part of the strict-mode subset; anyOf accepts the
      // same shapes (the server still validates the original oneOf).
      if (node.contains("oneOf"))
      {
        if (node.contains("anyOf"))
          return false;
        node["anyOf"] = std::move(node["oneOf"]);
        node.erase("oneOf");
      }

      // const -> enum (strict mode has enum, not const).
      if (node.contains("const"))
      {
        if (node.contains("enum"))
          return false;
        node["enum"] = json::array({node["const"]});
        node.erase("const");
      }

      // Drop annotation and constraint keywords; reject anything else
      // that is not part of the strict-mode subset.
      for (auto it = node.begin(); it != node.end();)
      {
        const std::string key = it.key();
        if (is_stripped_keyword(key))
        {
          it = node.erase(it);
          continue;
        }
        if (!is_supported_keyword(key))
          return false;
        ++it;
      }

      // "type" must be a single known type.
      if (node.contains("type"))
      {
        if (!node["type"].is_string())
          return false;
        const auto& type = node["type"].get_ref<const std::string&>();
        if (type != "object" && type != "array" && type != "string" && type != "number" &&
            type != "integer" && type != "boolean" && type != "null")
        {
          return false;
        }
      }

      if (node.contains("anyOf"))
      {
        // A union cannot be combined with the other structural keywords
        // in the strict-mode subset.
        if (node.contains("type") || node.contains("properties") || node.contains("items") ||
            node.contains("enum") || node.contains("required") || node.contains("additionalProperties"))
        {
          return false;
        }
        if (!node["anyOf"].is_array() || node["anyOf"].empty())
          return false;
        for (auto& branch : node["anyOf"])
        {
          if (!normalize_strict_node(branch))
            return false;
        }
        return true;
      }

      const bool is_object =
        node.contains("properties") || (node.contains("type") && node["type"] == "object");
      if (is_object)
      {
        if (!normalize_strict_object(node))
          return false;
      }
      else if (node.contains("required") || node.contains("additionalProperties"))
      {
        return false; // object-only keywords on a non-object node
      }

      if (node.contains("items"))
      {
        if (!node["items"].is_object())
          return false; // tuple-style items are not supported
        if (!normalize_strict_node(node["items"]))
          return false;
      }
      else if (node.contains("type") && node["type"] == "array")
      {
        return false; // strict mode needs an item schema
      }

      if (node.contains("enum"))
      {
        if (!node["enum"].is_array() || node["enum"].empty())
          return false;
        for (const auto& value : node["enum"])
        {
          if (!value.is_primitive())
            return false;
        }
        if (!node.contains("type"))
        {
          auto inferred = infer_enum_type(node["enum"]);
          if (!inferred)
            return false;
          node["type"] = std::move(*inferred);
        }
      }

      // A node with no type, union, or enum cannot constrain the value.
      return node.contains("type") || node.contains("enum");
    }

    // Resolve the object schema for a value: the node itself when it
    // declares "properties", otherwise the first anyOf branch that does.
    inline const json* resolve_object_schema(const json& schema)
    {
      if (!schema.is_object())
        return nullptr;
      if (schema.contains("properties") && schema["properties"].is_object())
        return &schema;
      if (schema.contains("anyOf") && schema["anyOf"].is_array())
      {
        for (const auto& branch : schema["anyOf"])
        {
          if (const json* found = resolve_object_schema(branch))
            return found;
        }
      }
      return nullptr;
    }

    // Resolve the item schema for an array value.
    inline const json* resolve_items_schema(const json& schema)
    {
      if (!schema.is_object())
        return nullptr;
      if (schema.contains("items") && schema["items"].is_object())
        return &schema["items"];
      if (schema.contains("anyOf") && schema["anyOf"].is_array())
      {
        for (const auto& branch : schema["anyOf"])
        {
          if (const json* found = resolve_items_schema(branch))
            return found;
        }
      }
      return nullptr;
    }
  } // namespace detail

  // Normalize a remote JSON schema into OpenAI-style strict form:
  // every object gets "additionalProperties": false and lists all its
  // properties in "required"; originally-optional properties become
  // nullable; oneOf becomes anyOf; const becomes enum; annotation and
  // constraint keywords are dropped. Returns nullopt when the schema
  // uses a construct that cannot be normalized safely.
  inline std::optional<json> normalize_strict_schema(const json& schema)
  {
    if (!schema.is_object())
      return std::nullopt;
    json normalized = schema;
    if (!detail::normalize_strict_node(normalized))
      return std::nullopt;
    // Tool parameters must be an object schema.
    if (!normalized.contains("type") || normalized["type"] != "object")
      return std::nullopt;
    return normalized;
  }

  // Drop null-valued members that the remote schema does not allow to
  // be null. Strict mode forces the model to send every property
  // (optional ones are nullable in the normalized schema), so these
  // nulls mean "not provided" and are removed before the call reaches
  // the MCP server.
  inline json strip_synthetic_nulls(const json& value, const json& schema)
  {
    if (value.is_object())
    {
      const json* object_schema = detail::resolve_object_schema(schema);
      if (!object_schema)
        return value;
      json out = json::object();
      for (const auto& [key, member] : value.items())
      {
        const json* prop = nullptr;
        if (object_schema->contains("properties") && (*object_schema)["properties"].contains(key))
          prop = &(*object_schema)["properties"][key];
        if (member.is_null())
        {
          // Keep nulls the remote schema genuinely allows; drop the
          // ones strict mode forced the model to send.
          if (prop && detail::schema_allows_null(*prop))
            out[key] = member;
        }
        else if (prop)
        {
          out[key] = strip_synthetic_nulls(member, *prop);
        }
        else
        {
          out[key] = member;
        }
      }
      return out;
    }
    if (value.is_array())
    {
      const json* items_schema = detail::resolve_items_schema(schema);
      if (!items_schema)
        return value;
      json out = json::array();
      for (const auto& element : value)
        out.push_back(strip_synthetic_nulls(element, *items_schema));
      return out;
    }
    return value;
  }
} // namespace mistral::mcp

#endif // MISTRAL_MCP_STRICT_SCHEMA_H
