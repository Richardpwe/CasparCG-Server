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

#include "router.h"

#include <common/os/extended_path.h>
#include <modules/ograf/manifest/registry.h>
#include <modules/ograf/runtime/action_dispatcher.h>
#include <modules/ograf/runtime/action_parameters.h>
#include <modules/ograf/service/graphics_service.h>

#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace caspar::protocol::ograf {

namespace {

using caspar::ograf::action_error;
using caspar::ograf::graphic_filter;
using caspar::ograf::manifest;
using caspar::ograf::render_target;

constexpr std::uintmax_t max_thumbnail_bytes = 8U * 1024U * 1024U;

class api_error : public std::runtime_error
{
  public:
    api_error(const unsigned int status, std::string message)
        : std::runtime_error(std::move(message))
        , status_(status)
    {
    }

    unsigned int status() const noexcept { return status_; }

  private:
    unsigned int status_;
};

std::string normalize_base_path(std::string path)
{
    if (path.empty() || path.front() != '/') {
        path.insert(path.begin(), '/');
    }
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

std::string_view relative_route(std::string_view path, const std::string_view base)
{
    if (base != "/") {
        if (!path.starts_with(base)) return {};
        path.remove_prefix(base.size());
    }
    if (path.empty()) return "/";
    return path.front() == '/' ? path : std::string_view{};
}

int hex_value(const char character)
{
    if (character >= '0' && character <= '9')
        return character - '0';
    if (character >= 'a' && character <= 'f')
        return character - 'a' + 10;
    if (character >= 'A' && character <= 'F')
        return character - 'A' + 10;
    return -1;
}

std::string url_decode(const std::string_view input, const bool plus_is_space = false)
{
    std::string result;
    result.reserve(input.size());
    for (std::size_t index = 0; index < input.size(); ++index) {
        if (input[index] == '%') {
            if (index + 2 >= input.size()) {
                throw api_error(400, "Invalid URL encoding");
            }
            const auto high = hex_value(input[index + 1]);
            const auto low  = hex_value(input[index + 2]);
            if (high < 0 || low < 0) {
                throw api_error(400, "Invalid URL encoding");
            }
            result.push_back(static_cast<char>((high << 4) | low));
            index += 2;
        } else if (plus_is_space && input[index] == '+') {
            result.push_back(' ');
        } else {
            result.push_back(input[index]);
        }
    }
    return result;
}

struct parsed_target
{
    std::string                                      path;
    std::vector<std::pair<std::string, std::string>> query;
    std::vector<std::pair<std::string, std::string>> encoded_query;
};

parsed_target parse_request_target(const std::string& target)
{
    parsed_target result;
    const auto    query_start = target.find('?');
    result.path               = target.substr(0, query_start);
    if (query_start == std::string::npos) {
        return result;
    }

    const auto  query = std::string_view(target).substr(query_start + 1);
    std::size_t start = 0;
    while (start <= query.size()) {
        const auto end       = query.find('&', start);
        const auto parameter = query.substr(start, end == std::string_view::npos ? query.size() - start : end - start);
        const auto equals    = parameter.find('=');
        const auto name = url_decode(parameter.substr(0, equals), true);
        const auto encoded_value =
            equals == std::string_view::npos ? std::string_view() : parameter.substr(equals + 1);
        result.query.emplace_back(name, url_decode(encoded_value, true));
        result.encoded_query.emplace_back(name, encoded_value);
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return result;
}

std::optional<std::string> query_value(const parsed_target& target, const std::string& name)
{
    const auto found = std::ranges::find_if(target.query, [&](const auto& entry) { return entry.first == name; });
    return found != target.query.end() ? std::optional(found->second) : std::nullopt;
}

std::optional<std::string> rfc3986_query_value(const parsed_target& target, const std::string& name)
{
    const auto found =
        std::ranges::find_if(target.encoded_query, [&](const auto& entry) { return entry.first == name; });
    return found != target.encoded_query.end() ? std::optional(url_decode(found->second)) : std::nullopt;
}

bool query_boolean(const parsed_target& target, const std::string& name, const bool fallback)
{
    const auto value = query_value(target, name);
    if (!value) {
        return fallback;
    }
    if (*value == "true") {
        return true;
    }
    if (*value == "false") {
        return false;
    }
    throw api_error(400, name + " query parameter must be true or false");
}

boost::json::value parse_json(const std::string& input, const std::string& description)
{
    boost::system::error_code error;
    auto                      result = boost::json::parse(input, error);
    if (error) {
        throw api_error(400, "Invalid " + description + " JSON: " + error.message());
    }
    return result;
}

const boost::json::object& require_object(const boost::json::value& value, const std::string& description)
{
    if (!value.is_object()) {
        throw api_error(400, description + " must be a JSON object");
    }
    return value.as_object();
}

const boost::json::value& require_member(const boost::json::object& object, const boost::json::string_view name)
{
    const auto* result = object.if_contains(name);
    if (result == nullptr) {
        throw api_error(400, "Required property " + std::string(name) + " is missing");
    }
    return *result;
}

std::string require_string(const boost::json::object& object, const boost::json::string_view name)
{
    const auto& value = require_member(object, name);
    if (!value.is_string()) {
        throw api_error(400, "Property " + std::string(name) + " must be a string");
    }
    return {value.as_string().data(), value.as_string().size()};
}

int require_integer(const boost::json::object& object, const boost::json::string_view name)
{
    const auto& value = require_member(object, name);
    if (value.is_int64() && value.as_int64() >= std::numeric_limits<int>::min() &&
        value.as_int64() <= std::numeric_limits<int>::max()) {
        return static_cast<int>(value.as_int64());
    }
    if (value.is_uint64() && value.as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        return static_cast<int>(value.as_uint64());
    }
    throw api_error(400, "Property " + std::string(name) + " must be an integer");
}

render_target parse_render_target(const boost::json::value& value)
{
    const auto& object = require_object(value, "renderTarget");
    return {require_integer(object, "channel"), require_integer(object, "layer")};
}

boost::json::object render_target_json(const render_target target)
{
    return {{"channel", target.channel}, {"layer", target.layer}};
}

boost::json::object graphic_list_info(const manifest& graphic)
{
    boost::json::object result{
        {"id", graphic.id},
        {"name", graphic.name},
        {"description", graphic.description},
    };
    if (const auto* thumbnails = graphic.raw.if_contains("thumbnails"); thumbnails != nullptr) {
        result["thumbnails"] = *thumbnails;
    }
    return result;
}

std::string ascii_lower(std::string value)
{
    std::ranges::transform(
        value, value.begin(), [](const unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return value;
}

bool path_is_inside(const std::filesystem::path& root, const std::filesystem::path& candidate)
{
    auto root_component      = root.begin();
    auto candidate_component = candidate.begin();
    for (; root_component != root.end(); ++root_component, ++candidate_component) {
        if (candidate_component == candidate.end()) {
            return false;
        }
#ifdef _WIN32
        const auto& left  = root_component->native();
        const auto& right = candidate_component->native();
        const bool  equal = std::ranges::equal(left, right, {}, [](const wchar_t value) { return std::towlower(value); },
                                               [](const wchar_t value) { return std::towlower(value); });
#else
        const bool equal = *root_component == *candidate_component;
#endif
        if (!equal) {
            return false;
        }
    }
    return candidate_component != candidate.end();
}

bool is_windows_drive_path(const std::string_view file)
{
    return file.size() >= 3 && std::isalpha(static_cast<unsigned char>(file[0])) && file[1] == ':' &&
           (file[2] == '/' || file[2] == '\\');
}

bool is_unc_or_device_path(const std::string_view file)
{
    return file.starts_with('\\') || file.starts_with("//");
}

bool has_uri_scheme(const std::string_view file)
{
    const auto colon = file.find(':');
    if (colon == std::string_view::npos || colon == 0 || is_windows_drive_path(file)) {
        return false;
    }
    if (!std::isalpha(static_cast<unsigned char>(file.front()))) {
        return false;
    }
    return std::ranges::all_of(file.substr(1, colon - 1), [](const unsigned char character) {
        return std::isalnum(character) || character == '+' || character == '-' || character == '.';
    });
}

bool is_declared_thumbnail(const manifest& graphic, const std::string& file)
{
    const auto* thumbnails = graphic.raw.if_contains("thumbnails");
    if (thumbnails == nullptr || !thumbnails->is_array()) {
        return false;
    }
    return std::ranges::any_of(thumbnails->as_array(), [&](const auto& value) {
        if (!value.is_object()) {
            return false;
        }
        const auto* declared_file = value.as_object().if_contains("file");
        return declared_file != nullptr && declared_file->is_string() &&
               std::string(declared_file->as_string()) == file;
    });
}

std::string thumbnail_content_type(const std::filesystem::path& path, const std::string_view bytes)
{
    const auto utf8_extension = path.extension().u8string();
    const auto extension = ascii_lower({utf8_extension.begin(), utf8_extension.end()});
    const auto byte      = [&](const std::size_t index) { return static_cast<unsigned char>(bytes[index]); };

    if (extension == ".png") {
        constexpr std::array<unsigned char, 8> signature{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
        const auto valid = bytes.size() >= signature.size() &&
                           std::ranges::equal(signature, bytes.substr(0, signature.size()), {}, std::identity{},
                                              [](const char value) { return static_cast<unsigned char>(value); });
        if (valid)
            return "image/png";
    } else if (extension == ".jpg" || extension == ".jpeg") {
        if (bytes.size() >= 3 && byte(0) == 0xff && byte(1) == 0xd8 && byte(2) == 0xff)
            return "image/jpeg";
    } else if (extension == ".gif") {
        if (bytes.starts_with("GIF87a") || bytes.starts_with("GIF89a"))
            return "image/gif";
    } else if (extension == ".webp") {
        if (bytes.size() >= 12 && bytes.substr(0, 4) == "RIFF" && bytes.substr(8, 4) == "WEBP")
            return "image/webp";
    } else {
        throw api_error(400, "Thumbnail image format is not supported");
    }

    throw api_error(400, "Thumbnail content does not match its declared image format");
}

std::string http_file_time(const std::filesystem::path& path)
{
    std::error_code error;
    const auto      file_time = std::filesystem::last_write_time(path, error);
    if (error) {
        return {};
    }
    const auto system_time = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        file_time - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    const auto seconds = std::chrono::system_clock::to_time_t(system_time);
    std::tm    utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    std::ostringstream result;
    result.imbue(std::locale::classic());
    result << std::put_time(&utc, "%a, %d %b %Y %H:%M:%S GMT");
    return result.str();
}

api_response thumbnail_response(const manifest&               graphic,
                                const std::filesystem::path& template_root,
                                const std::string&           file)
{
    if (file.empty()) {
        throw api_error(400, "file query parameter must not be empty");
    }
    if (std::ranges::any_of(file, [](const unsigned char character) { return character < 0x20; })) {
        throw api_error(400, "file query parameter contains control characters");
    }
    if (!is_declared_thumbnail(graphic, file)) {
        throw api_error(404, "Thumbnail is not declared by the OGraf graphic");
    }
    if (is_unc_or_device_path(file)) {
        throw api_error(400, "UNC and device thumbnail paths are not allowed");
    }
    if (has_uri_scheme(file)) {
        throw api_error(400, "URI thumbnail references are not proxied by this server");
    }

    std::error_code filesystem_error;
    const auto      root = std::filesystem::weakly_canonical(extended_file_path(template_root), filesystem_error);
    if (filesystem_error) {
        throw std::runtime_error("Could not resolve OGraf template path: " + filesystem_error.message());
    }

    const auto reference  = std::filesystem::u8path(file);
    const auto unresolved = reference.is_absolute() ? reference : graphic.manifest_path.parent_path() / reference;
    const auto resolved   = std::filesystem::weakly_canonical(extended_file_path(unresolved), filesystem_error);
    if (filesystem_error) {
        if (filesystem_error == std::errc::no_such_file_or_directory ||
            filesystem_error == std::errc::not_a_directory) {
            throw api_error(404, "Thumbnail file does not exist");
        }
        throw std::runtime_error("Could not resolve OGraf thumbnail file: " + filesystem_error.message());
    }
    if (!path_is_inside(ordinary_file_path(root), ordinary_file_path(resolved))) {
        throw api_error(400, "Thumbnail resolves outside the OGraf template path");
    }
    const auto native_file  = extended_file_path(resolved);
    const auto regular_file = std::filesystem::is_regular_file(native_file, filesystem_error);
    if (filesystem_error) {
        if (filesystem_error == std::errc::no_such_file_or_directory ||
            filesystem_error == std::errc::not_a_directory) {
            throw api_error(404, "Thumbnail file does not exist");
        }
        throw std::runtime_error("Could not inspect OGraf thumbnail file: " + filesystem_error.message());
    }
    if (!regular_file) {
        throw api_error(404, "Thumbnail file does not exist");
    }

    const auto size = std::filesystem::file_size(native_file, filesystem_error);
    if (filesystem_error) {
        throw std::runtime_error("Could not read OGraf thumbnail size: " + filesystem_error.message());
    }
    if (size > max_thumbnail_bytes) {
        throw api_error(400, "Thumbnail exceeds the 8388608 byte limit");
    }

    errno = 0;
    std::ifstream stream(native_file, std::ios::binary);
    if (!stream) {
        const auto open_error = errno;
        if (open_error == ENOENT || open_error == ENOTDIR) {
            throw api_error(404, "Thumbnail file does not exist");
        }
        const auto message = open_error == 0
            ? std::string("unknown error")
            : std::error_code(open_error, std::generic_category()).message();
        throw std::runtime_error("Could not open OGraf thumbnail file: " + message);
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (stream.gcount() != static_cast<std::streamsize>(bytes.size())) {
        throw std::runtime_error("Could not read complete OGraf thumbnail file");
    }

    const auto content_type  = thumbnail_content_type(reference, bytes);
    const auto modified      = http_file_time(native_file);
    std::uint64_t content_hash = 1469598103934665603ULL;
    for (const unsigned char value : bytes) {
        content_hash ^= value;
        content_hash *= 1099511628211ULL;
    }
    std::ostringstream etag;
    etag << '"' << std::hex << content_hash << '-' << size << '"';

    api_response result{200, content_type, std::move(bytes)};
    result.headers.emplace_back("Cache-Control", "private, max-age=300");
    result.headers.emplace_back("ETag", etag.str());
    if (!modified.empty()) {
        result.headers.emplace_back("Last-Modified", modified);
    }
    result.headers.emplace_back("X-Content-Type-Options", "nosniff");
    return result;
}

std::string iso_file_time(const std::time_t seconds)
{
    std::tm    utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    std::ostringstream result;
    result << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return result.str();
}

boost::json::object instance_json(const caspar::ograf::graphic_instance& instance)
{
    return {
        {"graphicInstanceId", instance.id},
        {"graphic", graphic_list_info(*instance.graphic)},
    };
}

boost::json::object target_info(caspar::ograf::graphics_service_interface& service, const render_target target)
{
    boost::json::array instances;
    for (const auto& instance : service.instances(target)) {
        instances.emplace_back(instance_json(instance));
    }
    return {
        {"renderTarget", render_target_json(target)},
        {"name", "Channel " + std::to_string(target.channel) + " layer " + std::to_string(target.layer)},
        {"description", "CasparCG stage layer"},
        {"graphicInstances", std::move(instances)},
    };
}

boost::json::object renderer_info(caspar::ograf::graphics_service_interface& service)
{
    boost::json::array targets;
    for (const auto target : service.targets()) {
        targets.emplace_back(target_info(service, target));
    }

    boost::json::object result{
        {"id", "casparcg"},
        {"name", "CasparCG"},
        {"description", "CasparCG native OGraf v1 real-time renderer"},
        {"customActions", boost::json::array()},
        {"renderTargetSchema",
         {
             {"type", "object"},
             {"properties",
              {
                  {"channel", {{"type", "integer"}}},
                  {"layer", {{"type", "integer"}}},
              }},
             {"required", {"channel", "layer"}},
             {"additionalProperties", false},
         }},
        {"status", {{"status", service.renderer_ready() ? "OK" : "ERROR"},
                    {"message", service.renderer_ready() ? "Renderer is running" : "CEF initialization failed"}}},
        {"renderTargets", std::move(targets)},
    };
    if (service.has_target({1, 0})) {
        result["renderCharacteristics"] = service.render_characteristics({1, 0});
    }
    return result;
}

api_response json_response(const boost::json::value& body, const unsigned int status = 200)
{
    return {status, "application/json", boost::json::serialize(body)};
}

std::string status_title(const unsigned int status)
{
    switch (status) {
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 403:
            return "Forbidden";
        case 409:
            return "Conflict";
        case 412:
            return "Precondition Failed";
        case 413:
            return "Payload Too Large";
        case 422:
            return "Unprocessable Content";
        case 500:
            return "Internal Server Error";
        case 550:
            return "Graphic Execution Failed";
        default:
            return "Request Failed";
    }
}

constexpr std::string_view renderer_prefix = "/renderers/";
constexpr std::string_view graphics_prefix = "/graphics/";
constexpr std::string_view thumbnail_suffix = "/thumbnail";
constexpr std::string_view stop_route      = "/target/graphicInstance/stopAction";
constexpr std::string_view clear_route     = "/target/graphicInstance/clear";

std::string_view renderer_resource(const std::string_view path)
{
    const auto rest = path.substr(renderer_prefix.size());
    const auto slash = rest.find('/');
    const auto renderer_id = url_decode(rest.substr(0, slash));
    if (renderer_id != "casparcg") {
        throw api_error(404, "Unknown OGraf renderer " + renderer_id);
    }
    return slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
}

struct action_request
{
    render_target       target;
    std::string         instance_id;
    boost::json::object params;
};

action_request parse_action_request(const std::string& body)
{
    const auto  document = parse_json(body, "request body");
    const auto& object   = require_object(document, "Request body");
    return {
        parse_render_target(require_member(object, "renderTarget")),
        require_string(object, "graphicInstanceId"),
        require_object(require_member(object, "params"), "params"),
    };
}

std::vector<graphic_filter> parse_filters(const boost::json::value& value)
{
    if (!value.is_array()) {
        throw api_error(400, "filters must be an array");
    }
    std::vector<graphic_filter> result;
    for (const auto& item : value.as_array()) {
        const auto&    object = require_object(item, "GraphicFilter");
        for (const auto& field : object) {
            const auto key = field.key();
            if (key != "renderTarget" && key != "graphicId" && key != "graphicInstanceId")
                throw api_error(400, "Unknown GraphicFilter selector: " + std::string(key));
        }
        graphic_filter filter;
        if (const auto* target = object.if_contains("renderTarget"); target != nullptr) {
            const auto& selector = require_object(*target, "GraphicFilter.renderTarget");
            for (const auto& field : selector) {
                const auto key = field.key();
                if (key != "channel" && key != "layer")
                    throw api_error(400, "Unknown GraphicFilter.renderTarget selector: " + std::string(key));
            }
            filter.target = parse_render_target(*target);
        }
        if (const auto* graphic = object.if_contains("graphicId"); graphic != nullptr) {
            if (!graphic->is_string())
                throw api_error(400, "GraphicFilter.graphicId must be a string");
            filter.graphic_id = std::string(graphic->as_string());
        }
        if (const auto* instance = object.if_contains("graphicInstanceId"); instance != nullptr) {
            if (!instance->is_string())
                throw api_error(400, "GraphicFilter.graphicInstanceId must be a string");
            filter.graphic_instance_id = std::string(instance->as_string());
        }
        result.push_back(std::move(filter));
    }
    return result;
}

} // namespace

api_response make_problem_response(const unsigned int status,
                                   const std::string& detail,
                                   const std::string& instance,
                                   const std::string& type)
{
    return {
        status,
        "application/json",
        boost::json::serialize(boost::json::object{
            {"type", type},
            {"title", status_title(status)},
            {"status", status},
            {"detail", detail},
            {"instance", instance},
        }),
    };
}

router::router(caspar::ograf::manifest_registry&          registry,
               caspar::ograf::graphics_service_interface& service,
               std::string                                base_path,
               std::string                                server_version)
    : registry_(registry)
    , service_(service)
    , base_path_(normalize_base_path(std::move(base_path)))
    , server_version_(std::move(server_version))
{
}

request_class router::classify(const api_request& request) const
{
    const auto path = relative_route(std::string_view(request.target).substr(0, request.target.find('?')), base_path_);
    if (request.method == "GET") {
        if (path == "/" || path == "/renderers") return request_class::status;
        if (path == "/graphics") return request_class::catalog;
        if (path.starts_with(graphics_prefix)) {
            const auto resource = path.substr(graphics_prefix.size());
            const auto slash = resource.find('/');
            if (!resource.empty() && (slash == std::string_view::npos ||
                                      (slash != 0 && resource.substr(slash) == thumbnail_suffix)))
                return request_class::catalog;
        }
    }
    if (path.starts_with(renderer_prefix)) {
        try {
            const auto resource = renderer_resource(path);
            if (request.method == "POST" && resource == stop_route) return request_class::stop;
            if (request.method == "PUT" && resource == clear_route) return request_class::clear;
            if (request.method == "GET" && (resource.empty() || resource == "/target")) return request_class::status;
        } catch (const api_error&) {
            // The router returns the original URL or renderer validation error.
        }
    }
    return request_class::normal;
}

api_response router::route(const api_request& request) const noexcept
{
    try {
        const auto target = parse_request_target(request.target);
        const auto path = relative_route(target.path, base_path_);
        if (path.empty()) {
            throw api_error(404, "Path is outside the OGraf API base path");
        }

        if (request.method == "OPTIONS") {
            return {204, "application/json", ""};
        }

        if (path == "/" && request.method == "GET") {
            return json_response(boost::json::object{
                {"name", "CasparCG"},
                {"description", "CasparCG Server with native OGraf v1 real-time rendering"},
                {"author", {{"name", "CasparCG contributors"}, {"url", "https://casparcg.com/"}}},
                {"version", server_version_},
            });
        }

        if (path == "/graphics" && request.method == "GET") {
            boost::json::array graphics;
            for (const auto& graphic : registry_.list()) {
                graphics.emplace_back(graphic_list_info(*graphic));
            }
            return json_response(boost::json::object{{"graphics", std::move(graphics)}});
        }

        if (path.starts_with(graphics_prefix)) {
            const auto resource = path.substr(graphics_prefix.size());
            if (resource.size() > thumbnail_suffix.size() && resource.ends_with(thumbnail_suffix)) {
                const auto encoded_graphic_id = resource.substr(0, resource.size() - thumbnail_suffix.size());
                if (encoded_graphic_id.empty() || encoded_graphic_id.find('/') != std::string::npos) {
                    throw api_error(404, "Unknown OGraf graphic");
                }
                const auto graphic_id = url_decode(encoded_graphic_id);
                if (request.method != "GET") {
                    throw api_error(405, "Method is not supported for this thumbnail resource");
                }
                auto file = rfc3986_query_value(target, "file");
                if (!file) {
                    throw api_error(400, "file query parameter is required");
                }
                const auto graphic = registry_.find(graphic_id);
                if (!graphic) {
                    throw api_error(404, "Unknown OGraf graphic " + graphic_id);
                }
                if (!is_declared_thumbnail(*graphic, *file)) {
                    // Browser URLSearchParams also encodes spaces as plus signs.
                    file = query_value(target, "file");
                }
                return thumbnail_response(*graphic, registry_.root(), *file);
            }

            const auto encoded_graphic_id = resource;
            if (encoded_graphic_id.empty() || encoded_graphic_id.find('/') != std::string::npos) {
                throw api_error(404, "Unknown OGraf graphic");
            }
            const auto graphic_id = url_decode(encoded_graphic_id);
            if (request.method == "DELETE") {
                const auto force = query_boolean(target, "force", false);
                std::optional<std::string> revision;
                if (request.if_match) {
                    const auto& tag = *request.if_match;
                    if (tag.size() < 3 || tag.front() != '"' || tag.back() != '"' || tag.find('"', 1) != tag.size() - 1) {
                        throw api_error(400, "Send one strong ETag from GET /graphics/{graphicId} in If-Match");
                    }
                    revision = tag.substr(1, tag.size() - 2);
                }
                const auto selection = registry_.tombstone_manifest(graphic_id, force, revision);
                if (const auto* failure = std::get_if<caspar::ograf::manifest_delete_failure>(&selection)) {
                    using caspar::ograf::manifest_delete_failure;
                    switch (*failure) {
                        case manifest_delete_failure::not_found:
                            throw api_error(404, "Unknown OGraf graphic " + graphic_id);
                        case manifest_delete_failure::revision_required:
                            throw api_error(409, "OGraf graphic ID has been reused or has multiple pending deletions. "
                                                 "Use If-Match with the ETag of the intended revision.");
                        case manifest_delete_failure::revision_mismatch:
                            throw api_error(412, "This OGraf revision is no longer installed or pending cleanup");
                    }
                }
                const auto& tombstone = std::get<caspar::ograf::manifest_tombstone>(selection);

                const auto cleanup_error = [&](const std::string& reason, std::string_view type = "about:blank") {
                    auto response = make_problem_response(500, reason + ". Retry with If-Match using the same ETag.",
                                                          request.target, std::string(type));
                    response.headers.emplace_back("ETag", '"' + tombstone.graphic->revision + '"');
                    return response;
                };
                try {
                    if (force) {
                        service_.force_delete(tombstone.graphic);
                    }
                    if (!registry_.remove_unused_tombstone(tombstone.graphic) && force) {
                        return cleanup_error("OGraf graphic cleanup is incomplete");
                    }
                } catch (const caspar::ograf::batch_interrupted& error) {
                    return cleanup_error(error.what(), "urn:casparcg:ograf:server-shutdown");
                } catch (const std::runtime_error& error) {
                    return cleanup_error(error.what());
                }
                return json_response(boost::json::object{});
            }
            if (request.method != "GET") {
                throw api_error(405, "Method is not supported for this graphics resource");
            }
            const auto graphic = registry_.find_package(graphic_id);
            if (!graphic) {
                throw api_error(404, "Unknown OGraf graphic " + graphic_id);
            }
            const auto          modified = iso_file_time(graphic->catalog_modified);
            boost::json::object metadata{{"createdAt", modified}};
            if (!modified.empty()) {
                metadata["updatedAt"] = modified;
            }
            // The pinned OpenAPI response requires both keys, though only graphic is described in properties.
            auto response = json_response(boost::json::object{
                {"graphic", graphic->raw},
                {"manifest", graphic->raw},
                {"metadata", std::move(metadata)},
            });
            response.headers.emplace_back("ETag", '"' + graphic->revision + '"');
            return response;
        }

        if (path == "/renderers" && request.method == "GET") {
            return json_response(boost::json::object{
                {"renderers",
                 boost::json::array{
                     boost::json::object{
                         {"id", "casparcg"},
                         {"name", "CasparCG"},
                         {"description", "CasparCG native OGraf v1 real-time renderer"},
                     },
                 }},
            });
        }

        if (!path.starts_with(renderer_prefix)) {
            throw api_error(404, "Unknown OGraf API endpoint");
        }
        const auto remainder = renderer_resource(path);

        if (remainder.empty() && request.method == "GET") {
            return json_response(boost::json::object{{"renderer", renderer_info(service_)}});
        }

        if (remainder == "/target" && request.method == "GET") {
            const auto serialized_target = query_value(target, "renderTarget");
            if (!serialized_target) {
                throw api_error(400, "renderTarget query parameter is required");
            }
            const auto target_value = parse_json(*serialized_target, "renderTarget");
            const auto parsed       = parse_render_target(target_value);
            if (!service_.has_target(parsed)) {
                throw api_error(404, "Unknown RenderTarget");
            }
            return json_response(target_info(service_, parsed));
        }

        if (remainder == "/target/graphicInstance/load" && request.method == "POST") {
            const auto  document      = parse_json(request.body, "request body");
            const auto& object        = require_object(document, "Request body");
            const auto  parsed_target = parse_render_target(require_member(object, "renderTarget"));
            const auto  graphic_id    = require_string(object, "graphicId");
            const auto& params        = require_object(require_member(object, "params"), "params");
            const auto  data          = require_member(params, "data");
            return json_response(service_.load(parsed_target, graphic_id, data).to_json());
        }

        if (remainder == "/target/graphicInstance/playAction" && request.method == "POST") {
            auto action   = parse_action_request(request.body);
            action.params = caspar::ograf::play_parameters(boost::json::serialize(action.params));
            const auto result = service_.play(action.target, action.instance_id, std::move(action.params));
            auto       body   = result.to_json();
            if (!result.current_step.has_value()) {
                body.erase("currentStep");
            }
            return json_response(std::move(body));
        }

        if (remainder == "/target/graphicInstance/updateAction" && request.method == "POST") {
            auto action = parse_action_request(request.body);
            if (action.params.if_contains("data") == nullptr) {
                throw api_error(400, "updateAction params.data is required");
            }
            if (const auto* skip = action.params.if_contains("skipAnimation"); skip != nullptr && !skip->is_bool()) {
                throw api_error(400, "skipAnimation must be a boolean");
            }
            return json_response(
                service_.update(action.target, action.instance_id, std::move(action.params)).to_json());
        }

        if (remainder == stop_route && request.method == "POST") {
            auto action   = parse_action_request(request.body);
            action.params = caspar::ograf::stop_parameters(boost::json::serialize(action.params));
            return json_response(service_.stop(action.target, action.instance_id, std::move(action.params)).to_json());
        }

        constexpr std::string_view custom_prefix = "/target/graphicInstance/customActions/";
        if (remainder.starts_with(custom_prefix) && request.method == "POST") {
            const auto encoded_custom_id = remainder.substr(custom_prefix.size());
            if (encoded_custom_id.empty() || encoded_custom_id.find('/') != std::string::npos) {
                throw api_error(404, "Unknown custom action");
            }
            const auto custom_id = url_decode(encoded_custom_id);
            auto action   = parse_action_request(request.body);
            require_member(action.params, "payload");
            action.params = caspar::ograf::custom_parameters(custom_id, boost::json::serialize(action.params));
            return json_response(
                service_.invoke_custom(action.target, action.instance_id, std::move(action.params)).to_json());
        }

        if (remainder == clear_route && request.method == "PUT") {
            const auto  document = parse_json(request.body, "request body");
            const auto& object   = require_object(document, "Request body");
            for (const auto& field : object) {
                if (field.key() != "filters")
                    throw api_error(400, "Unknown Clear request field: " + std::string(field.key()));
            }

            const auto         filters = parse_filters(require_member(object, "filters"));
            boost::json::array cleared;
            for (const auto& instance : service_.clear(filters)) {
                cleared.emplace_back(boost::json::object{
                    {"renderTarget", render_target_json(instance.target)},
                    {"graphicInstanceId", instance.instance.id},
                });
            }
            return json_response(boost::json::object{{"graphicInstances", std::move(cleared)}});
        }

        constexpr std::string_view renderer_custom_prefix = "/customActions/";
        if (remainder.starts_with(renderer_custom_prefix)) {
            throw api_error(404, "CasparCG declares no renderer custom actions");
        }

        throw api_error(404, "Unknown OGraf API endpoint");
    } catch (const api_error& error) {
        return make_problem_response(error.status(), error.what(), request.target);
    } catch (const action_error& error) {
        const auto status = error.status_code() >= 400 && error.status_code() < 500
                                ? static_cast<unsigned int>(error.status_code())
                                : 500U;
        return make_problem_response(status, error.what(), request.target);
    } catch (const caspar::ograf::graphic_exception& error) {
        return make_problem_response(550, error.what(), request.target);
    } catch (const caspar::ograf::batch_interrupted& error) {
        return make_problem_response(500, error.what(), request.target, "urn:casparcg:ograf:server-shutdown");
    } catch (const std::exception& error) {
        return make_problem_response(500, error.what(), request.target);
    } catch (...) {
        return make_problem_response(500, "Unknown internal error", request.target);
    }
}

} // namespace caspar::protocol::ograf
