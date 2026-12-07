/*
 * Copyright (c) 2026 CasparCG contributors
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "schema_validator.h"

#include "ograf_schema_action.h"
#include "ograf_schema_boolean_constraint.h"
#include "ograf_schema_gdd_basic_types.h"
#include "ograf_schema_gdd_object.h"
#include "ograf_schema_gdd_playout_options.h"
#include "ograf_schema_gdd_types.h"
#include "ograf_schema_graphics.h"
#include "ograf_schema_number_constraint.h"
#include "ograf_schema_string_constraint.h"

#include <boost/json/serialize.hpp>

#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>

#include <cstdint>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace caspar::ograf {

namespace {

using json = jsoncons::json;
using compiled_schema = jsoncons::jsonschema::json_schema<json>;
using schema_map = std::unordered_map<std::string, json>;

json parse_embedded(const std::uint8_t* source)
{
    return json::parse(reinterpret_cast<const char*>(source));
}

jsoncons::jsonschema::evaluation_options schema_options()
{
    jsoncons::jsonschema::evaluation_options options;
    options.default_version(jsoncons::jsonschema::schema_version::draft202012());
    options.require_format_validation(false);
    return options;
}

schema_map load_embedded_schemas()
{
    schema_map result;
    const std::uint8_t* sources[] = {
        schemas::graphics,          schemas::action,         schemas::boolean_constraint,
        schemas::number_constraint, schemas::string_constraint, schemas::gdd_basic_types,
        schemas::gdd_types,         schemas::gdd_object,    schemas::gdd_playout_options,
    };
    for (const auto* source : sources) {
        auto schema = parse_embedded(source);
        if (!schema.is_object() || !schema.contains("$id") || !schema.at("$id").is_string()) {
            throw std::runtime_error("Embedded OGraf JSON schema has no $id");
        }
        const auto id = schema.at("$id").as<std::string>();
        if (!result.emplace(id, std::move(schema)).second) {
            throw std::runtime_error("Duplicate embedded OGraf JSON schema: " + id);
        }
    }
    return result;
}

const schema_map& embedded_schemas()
{
    static const auto result = load_embedded_schemas();
    return result;
}

json resolve_embedded(const jsoncons::uri& uri)
{
    const auto& schemas = embedded_schemas();
    const auto found = schemas.find(uri.base().string());
    return found == schemas.end() ? json::null() : found->second;
}

std::vector<std::string> validate_document(const compiled_schema& schema, const boost::json::value& instance)
{
    std::vector<std::string> errors;
    const auto document = json::parse(boost::json::serialize(instance));
    const auto reporter = [&errors](const jsoncons::jsonschema::validation_message& message) {
        errors.push_back("$" + message.instance_location().string() + ": " + message.message());
        return jsoncons::jsonschema::walk_result::advance;
    };
    schema.validate(document, reporter);
    return errors;
}

} // namespace

class schema_validator::implementation
{
    std::unordered_map<std::string, std::shared_ptr<const compiled_schema>> compiled_;

  public:
    implementation()
    {
        const auto options = schema_options();
        for (const auto& [id, schema] : embedded_schemas()) {
            compiled_.emplace(id,
                              std::make_shared<const compiled_schema>(
                                  jsoncons::jsonschema::make_json_schema(schema, id, resolve_embedded, options)));
        }
    }

    std::vector<std::string> validate(const boost::json::value& instance, const std::string& schema_id) const
    {
        const auto found = compiled_.find(schema_id);
        if (found == compiled_.end()) {
            return {"$: unknown JSON schema " + schema_id};
        }
        return validate_document(*found->second, instance);
    }

};

class compiled_payload_schema::implementation
{
  public:
    compiled_schema compiled;

    explicit implementation(const boost::json::value& input)
        : compiled([&input] {
            const auto schema = json::parse(boost::json::serialize(input));
            const auto options = schema_options();
            const auto meta = json::parse(R"({"$ref":"https://json-schema.org/draft/2020-12/schema"})");
            const auto meta_compiled = jsoncons::jsonschema::make_json_schema(meta, resolve_embedded, options);
            meta_compiled.validate(schema);
            return jsoncons::jsonschema::make_json_schema(schema, resolve_embedded, options);
        }())
    {
    }
};

compiled_payload_schema::compiled_payload_schema(const boost::json::value& schema)
    : impl_(std::make_shared<const implementation>(schema))
{
}

std::vector<std::string> compiled_payload_schema::validate(const boost::json::value& instance) const
{
    return validate_document(impl_->compiled, instance);
}

schema_validator::schema_validator()
    : impl_(std::make_shared<const implementation>())
{
}

std::vector<std::string> schema_validator::validate(const boost::json::value& instance,
                                                    const std::string&        schema_id) const
{
    return impl_->validate(instance, schema_id);
}

std::shared_ptr<const compiled_payload_schema> schema_validator::compile(const boost::json::value& schema) const
{
    return std::make_shared<const compiled_payload_schema>(schema);
}

const schema_validator& v1_schema_validator()
{
    static const schema_validator instance;
    return instance;
}

} // namespace caspar::ograf
