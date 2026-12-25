/**
 * @file mcp_tool.h
 * @brief Tool definitions and helper functions for MCP
 * 
 * This file provides tool-related functionality and abstractions for the MCP protocol.
 */

#ifndef MCP_TOOL_H
#define MCP_TOOL_H

#include "mcp_message.h"
#include <functional>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace mcp {

// MCP Tool definition
struct tool {
    std::string name;
    std::string description;
    json parameters_schema;
    json annotations;  // Optional tool annotations (2025-03-26 spec)
    json output_schema; // Optional schema of tool_result::structured_content; null means none

    // Convert to JSON for API documentation
    json to_json() const {
        json j = {
            {"name", name},
            {"description", description},
            {"inputSchema", parameters_schema}
        };
        if (!annotations.is_null() && !annotations.empty()) {
            j["annotations"] = annotations;
        }
        if (!output_schema.is_null()) {
            j["outputSchema"] = output_schema;
        }
        return j;
    }

    // Read a tool from a tools/list result. Only the name is required.
    static tool from_json(const json& j) {
        tool t;
        t.name = j.at("name").get<std::string>();
        if (j.contains("description") && j["description"].is_string()) {
            t.description = j["description"].get<std::string>();
        }
        if (j.contains("inputSchema")) t.parameters_schema = j["inputSchema"];
        if (j.contains("annotations")) t.annotations = j["annotations"];
        if (j.contains("outputSchema")) t.output_schema = j["outputSchema"];
        return t;
    }
};

/**
 * @brief Everything a tool call can answer with.
 *
 * Return this from a tool handler that needs more than content. Null means
 * absent for structured_content and meta; otherwise both must be objects.
 *
 * Do not make this convertible to json: register_tool() tells the handlers that
 * return it from those that return only content by that difference.
 */
struct tool_result {
    json content = json::array();
    // For programs. If content is empty, it also gets this as text, for clients
    // that do not read structured results.
    json structured_content;
    json meta;
    // The call failed in a way the model should see and may correct.
    bool is_error = false;
};

/**
 * @class tool_builder
 * @brief Utility class for building tools with a fluent API
 * 
 * The tool_builder class provides a simple way to create tools with
 * a fluent (chain-based) API.
 */
class tool_builder {
public:
    /**
     * @brief Constructor
     * @param name The name of the tool
     */
    explicit tool_builder(const std::string& name);
    
    /**
     * @brief Set the tool description
     * @param description The description
     * @return Reference to this builder
     */
    tool_builder& with_description(const std::string& description);
    
    /**
     * @brief Add a string parameter
     * @param name The parameter name
     * @param description The parameter description
     * @param required Whether the parameter is required
     * @return Reference to this builder
     */
    tool_builder& with_string_param(const std::string& name, 
                                   const std::string& description, 
                                   bool required = true);
    
    /**
     * @brief Add a number parameter
     * @param name The parameter name
     * @param description The parameter description
     * @param required Whether the parameter is required
     * @return Reference to this builder
     */
    tool_builder& with_number_param(const std::string& name, 
                                   const std::string& description, 
                                   bool required = true);
    
    /**
     * @brief Add a boolean parameter
     * @param name The parameter name
     * @param description The parameter description
     * @param required Whether the parameter is required
     * @return Reference to this builder
     */
    tool_builder& with_boolean_param(const std::string& name, 
                                    const std::string& description, 
                                    bool required = true);
    
    /**
     * @brief Add an array parameter
     * @param name The parameter name
     * @param description The parameter description
     * @param item_type The type of the array items ("string", "number", "object", etc.)
     * @param required Whether the parameter is required
     * @return Reference to this builder
     */
    tool_builder& with_array_param(const std::string& name, 
                                  const std::string& description,
                                  const std::string& item_type,
                                  bool required = true);
    
    /**
     * @brief Add an object parameter
     * @param name The parameter name
     * @param description The parameter description
     * @param properties JSON schema for the object properties
     * @param required Whether the parameter is required
     * @return Reference to this builder
     */
    tool_builder& with_object_param(const std::string& name, 
                                   const std::string& description,
                                   const json& properties,
                                   bool required = true);
    
    /**
     * @brief Set tool annotations (2025-03-26 spec)
     * @param annotations JSON object with annotation hints
     * @return Reference to this builder
     */
    tool_builder& with_annotations(const json& annotations);

    /**
     * @brief Set the schema of the tool's structured content (2025-06-18 spec)
     * @param schema A JSON Schema whose root type is "object"
     * @return Reference to this builder
     *
     * The handler must then return a tool_result whose structured_content
     * matches, except for errors.
     */
    tool_builder& with_output_schema(const json& schema);

    /**
     * @brief Build the tool
     * @return The constructed tool
     */
    tool build() const;

private:
    std::string name_;
    std::string description_;
    json parameters_;
    json annotations_;
    json output_schema_;
    std::vector<std::string> required_params_;
    
    // Helper to add a parameter of any type
    tool_builder& add_param(const std::string& name, 
                           const std::string& description, 
                           const std::string& type, 
                           bool required);
};

/**
 * @brief Create a simple tool with a function-based approach
 * @param name Tool name
 * @param description Tool description
 * @param handler Function to handle tool invocations
 * @param parameter_definitions A vector of parameter definitions as {name, description, type, required}
 * @return The created tool
 */
inline tool create_tool(
    const std::string& name,
    const std::string& description,
    const std::vector<std::tuple<std::string, std::string, std::string, bool>>& parameter_definitions) {
    
    tool_builder builder(name);
    builder.with_description(description);
    
    for (const auto& [param_name, param_desc, param_type, required] : parameter_definitions) {
        if (param_type == "string") {
            builder.with_string_param(param_name, param_desc, required);
        } else if (param_type == "number") {
            builder.with_number_param(param_name, param_desc, required);
        } else if (param_type == "boolean") {
            builder.with_boolean_param(param_name, param_desc, required);
        } else if (param_type == "array") {
            builder.with_array_param(param_name, param_desc, "string", required);
        } else if (param_type == "object") {
            builder.with_object_param(param_name, param_desc, json::object(), required);
        }
    }
    
    return builder.build();
}

} // namespace mcp

#endif // MCP_TOOL_H