#include <boost/test/unit_test.hpp>

#include <common/os/extended_path.h>
#include <modules/ograf/manifest/registry.h>
#include <modules/ograf/manifest/schema_validator.h>
#include <modules/ograf/runtime/action_dispatcher.h>
#include <modules/ograf/service/graphics_service.h>

#include <protocol/ograf/http_server.h>
#include <protocol/ograf/router.h>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/write.hpp>
#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

class empty_graphics_service : public caspar::ograf::graphics_service_interface
{
  public:
    bool                                         clear_called = false;
    std::vector<caspar::ograf::graphic_filter>    last_clear_filters;
    std::shared_ptr<const caspar::ograf::manifest> last_forced_generation;
    bool                                         target_available = false;
    std::vector<caspar::ograf::located_instance> located;
    std::string                                  last_operation;
    caspar::ograf::render_target                 last_target;
    std::string                                  last_id;
    boost::json::value                           last_data;
    boost::json::object                          last_params;
    std::function<caspar::ograf::action_result()> play_override;

    caspar::ograf::action_result load(caspar::ograf::render_target target,
                                      const std::string&           graphic_id,
                                      boost::json::value           data,
                                      std::optional<int>,
                                      bool) override
    {
        last_operation = "load";
        last_target    = target;
        last_id        = graphic_id;
        last_data      = std::move(data);
        return success("loaded-instance");
    }

    caspar::ograf::action_result
    play(caspar::ograf::render_target target, const std::string& instance_id, boost::json::object params) override
    {
        if (play_override) {
            return play_override();
        }
        return record("play", target, instance_id, std::move(params));
    }

    caspar::ograf::action_result
    update(caspar::ograf::render_target target, const std::string& instance_id, boost::json::object params) override
    {
        return record("update", target, instance_id, std::move(params));
    }

    caspar::ograf::action_result
    stop(caspar::ograf::render_target target, const std::string& instance_id, boost::json::object params) override
    {
        return record("stop", target, instance_id, std::move(params));
    }

    caspar::ograf::action_result invoke_custom(caspar::ograf::render_target target,
                                               const std::string&           instance_id,
                                               boost::json::object          params) override
    {
        return record("custom", target, instance_id, std::move(params));
    }

    caspar::ograf::action_result dispose(caspar::ograf::render_target, const std::string&) override { return {}; }

    std::vector<caspar::ograf::located_instance> clear(const std::vector<caspar::ograf::graphic_filter>& filters) override
    {
        clear_called = true;
        last_clear_filters = filters;
        return std::exchange(located, {});
    }

    void force_delete(const std::shared_ptr<const caspar::ograf::manifest>& generation) override
    {
        last_forced_generation = generation;
        std::erase_if(located, [&](const auto& entry) {
            return entry.instance.graphic->lifetime == generation->lifetime;
        });
    }

    std::vector<caspar::ograf::render_target> targets() override
    {
        return target_available ? std::vector<caspar::ograf::render_target>{{1, 20}} : std::vector<caspar::ograf::render_target>{};
    }

    std::vector<caspar::ograf::graphic_instance> instances(caspar::ograf::render_target) override { return {}; }

    std::vector<caspar::ograf::located_instance> all_instances() override { return located; }

    boost::json::object render_characteristics(caspar::ograf::render_target) const override { return {}; }

    bool has_target(caspar::ograf::render_target) const override { return target_available; }
    bool renderer_ready() const override { return ready; }
    bool ready = true;

  private:
    static caspar::ograf::action_result success(const std::string& instance_id)
    {
        return {200, "OK", boost::json::object{}, std::nullopt, instance_id};
    }

    caspar::ograf::action_result record(std::string                  operation,
                                        caspar::ograf::render_target target,
                                        std::string                  instance_id,
                                        boost::json::object          params)
    {
        last_operation = std::move(operation);
        last_target    = target;
        last_id        = std::move(instance_id);
        last_params    = std::move(params);
        return success(last_id);
    }
};

std::filesystem::path api_test_root()
{
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    auto       root   = std::filesystem::temp_directory_path() / ("casparcg-ograf-api-" + std::to_string(suffix));
    std::filesystem::create_directories(root);
    return root;
}

void write_binary_file(const std::filesystem::path& path, const std::string_view contents)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary);
    stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

void add_api_graphic(const std::filesystem::path& root,
                     const std::string&           id,
                     const std::string&           thumbnails_json = {})
{
    std::ofstream(root / "graphic.mjs") << "export default class Graphic extends HTMLElement {}";
    std::ofstream manifest(root / "graphic.ograf.json");
    manifest << R"({"$schema":")" << caspar::ograf::GRAPHICS_SCHEMA_V1 << R"(",)"
             << R"("id":")" << id << R"(",)"
             << R"("name":"API test","main":"graphic.mjs","supportsRealTime":true,"supportsNonRealTime":false)";
    if (!thumbnails_json.empty()) {
        manifest << R"(,"thumbnails":)" << thumbnails_json;
    }
    manifest << '}';
}

bool has_tombstone(const std::filesystem::path& root)
{
    return std::ranges::any_of(std::filesystem::recursive_directory_iterator(root), [](const auto& entry) {
        return entry.path().filename().string().find(".casparcg-ograf-tombstone-") != std::string::npos;
    });
}

std::set<std::pair<std::string, std::string>> openapi_operations(const std::filesystem::path& snapshot)
{
    std::ifstream stream(snapshot);
    if (!stream) {
        throw std::runtime_error("Could not open OGraf OpenAPI snapshot");
    }

    const std::regex                              path_pattern(R"(^  (/[^:]*):\s*$)");
    const std::regex                              operation_pattern(R"(^    (get|post|put|delete):\s*$)");
    std::set<std::pair<std::string, std::string>> result;
    std::string                                   current_path;
    std::string                                   line;
    std::smatch                                   match;
    while (std::getline(stream, line)) {
        if (std::regex_match(line, match, path_pattern)) {
            current_path = match[1].str();
        } else if (!current_path.empty() && std::regex_match(line, match, operation_pattern)) {
            auto method = match[1].str();
            std::ranges::transform(method, method.begin(), [](const unsigned char character) {
                return static_cast<char>(std::toupper(character));
            });
            result.emplace(current_path, std::move(method));
        }
    }
    return result;
}

std::set<std::pair<std::string, std::string>> pinned_openapi_operations()
{
    return {
        {"/", "GET"},
        {"/graphics", "GET"},
        {"/graphics/{graphicId}", "GET"},
        {"/graphics/{graphicId}", "DELETE"},
        {"/graphics/{graphicId}/thumbnail", "GET"},
        {"/renderers", "GET"},
        {"/renderers/{rendererId}", "GET"},
        {"/renderers/{rendererId}/target", "GET"},
        {"/renderers/{rendererId}/customActions/{customActionId}", "POST"},
        {"/renderers/{rendererId}/target/graphicInstance/clear", "PUT"},
        {"/renderers/{rendererId}/target/graphicInstance/load", "POST"},
        {"/renderers/{rendererId}/target/graphicInstance/updateAction", "POST"},
        {"/renderers/{rendererId}/target/graphicInstance/playAction", "POST"},
        {"/renderers/{rendererId}/target/graphicInstance/stopAction", "POST"},
        {"/renderers/{rendererId}/target/graphicInstance/customActions/{customActionId}", "POST"},
    };
}

std::optional<std::string> response_header(const caspar::protocol::ograf::api_response& response,
                                           const std::string_view                       name)
{
    const auto found = std::ranges::find_if(response.headers, [&](const auto& header) { return header.first == name; });
    if (found == response.headers.end()) {
        return std::nullopt;
    }
    return found->second;
}

std::string png_image(const std::string_view suffix = {})
{
    std::string result("\x89PNG\r\n\x1a\n\0", 9);
    result.append(suffix);
    return result;
}

std::string png_image_with_size(const std::size_t size)
{
    constexpr std::string_view signature("\x89PNG\r\n\x1a\n", 8);
    if (size < signature.size()) {
        throw std::invalid_argument("PNG fixture size is smaller than its signature");
    }
    std::string result(size, '\0');
    std::ranges::copy(signature, result.begin());
    return result;
}

std::string url_encode_query_value(const std::string_view value)
{
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string                result;
    result.reserve(value.size());
    for (const unsigned char character : value) {
        if (std::isalnum(character) || character == '-' || character == '.' || character == '_' || character == '~') {
            result.push_back(static_cast<char>(character));
        } else {
            result.push_back('%');
            result.push_back(hex[character >> 4]);
            result.push_back(hex[character & 0x0f]);
        }
    }
    return result;
}

std::string file_contents(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

std::string text_section(const std::string& text, const std::string_view begin, const std::string_view end)
{
    const auto begin_position = text.find(begin);
    if (begin_position == std::string::npos) {
        return {};
    }
    const auto end_position = text.find(end, begin_position + begin.size());
    return text.substr(begin_position,
                       end_position == std::string::npos ? std::string::npos : end_position - begin_position);
}

} // namespace

BOOST_AUTO_TEST_CASE(api_router_exposes_server_graphics_and_renderer_info)
{
    const auto                       root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1/");

    const auto server = router.route({"GET", "/ograf/v1/", ""});
    BOOST_TEST(server.status == 200);
    const auto server_json = boost::json::parse(server.body).as_object();
    BOOST_TEST(server_json.at("name").as_string() == "CasparCG");

    const auto graphics = router.route({"GET", "/ograf/v1/graphics", ""});
    BOOST_TEST(graphics.status == 200);
    BOOST_TEST(boost::json::parse(graphics.body).as_object().at("graphics").as_array().empty());

    const auto renderers = router.route({"GET", "/ograf/v1/renderers", ""});
    BOOST_TEST(renderers.status == 200);
    BOOST_TEST(boost::json::parse(renderers.body)
                   .as_object()
                   .at("renderers")
                   .as_array()
                   .front()
                   .as_object()
                   .at("id")
                   .as_string() == "casparcg");

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_router_returns_rfc7807_errors)
{
    const auto                       root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");

    const auto missing = router.route({"GET", "/other", ""});
    BOOST_TEST(missing.status == 404);
    BOOST_TEST(missing.content_type == "application/json");
    const auto problem = boost::json::parse(missing.body).as_object();
    BOOST_TEST(problem.at("status").as_int64() == 404);
    BOOST_TEST(problem.at("instance").as_string() == "/other");

    const auto malformed_target = router.route({"GET", "/ograf/v1/renderers/casparcg/target?renderTarget=%7B", ""});
    BOOST_TEST(malformed_target.status == 400);

    const auto form_encoded_target = router.route(
        {"GET",
         "/ograf/v1/renderers/casparcg/target?renderTarget=%7B%22channel%22%3A+1%2C+%22layer%22%3A+20%7D",
         ""});
    BOOST_TEST(form_encoded_target.status == 404);

    const auto options = router.route({"OPTIONS", "/ograf/v1/graphics", ""});
    BOOST_TEST(options.status == 204);

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_router_accepts_root_base_path_and_decodes_action_id_once)
{
    const auto                       root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/");

    BOOST_TEST(router.route({"GET", "/", ""}).status == 200);
    BOOST_TEST(router.route({"GET", "/graphics", ""}).status == 200);

    const auto action = router.route(
        {"POST",
         "/renderers/casparcg/target/graphicInstance/customActions/a%2Fb%252Fc",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"payload":{}}})"});
    BOOST_TEST(action.status == 200);
    BOOST_TEST(service.last_params.at("id").as_string() == "a/b%2Fc");

    const auto malformed = router.route({"GET", "/graphics/bad%2", ""});
    BOOST_TEST(malformed.status == 400);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_router_keeps_graphic_result_status_inside_http_success)
{
    const auto                       root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");
    service.play_override = [] {
        return caspar::ograf::action_result{
            422, "Graphic rejected play", boost::json::object{{"reason", "invalid state"}}, 3, "instance-1"};
    };

    const auto result = router.route(
        {"POST",
         "/ograf/v1/renderers/casparcg/target/graphicInstance/playAction",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"delta":1}})"});
    BOOST_TEST(result.status == 200);
    const auto body = boost::json::parse(result.body).as_object();
    BOOST_TEST(body.at("statusCode").as_int64() == 422);
    BOOST_TEST(body.at("statusMessage").as_string() == "Graphic rejected play");
    BOOST_TEST(body.at("result").as_object().at("reason").as_string() == "invalid state");
    BOOST_TEST(body.at("currentStep").as_int64() == 3);
    BOOST_TEST(body.at("graphicInstanceId").as_string() == "instance-1");
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_router_play_action_only_includes_defined_steps)
{
    const auto                      root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service          service;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");

    struct play_case
    {
        const char*                 scenario;
        std::optional<std::int64_t> step;
    };
    const play_case cases[] = {{"first step", 0},
                               {"positive step", 3},
                               {"graphic with stepCount 0", std::nullopt},
                               {"graphic at end", std::nullopt}};
    for (const auto& test : cases) {
        BOOST_TEST_CONTEXT(test.scenario) {
            service.play_override = [&] {
                return caspar::ograf::action_result{200, "OK", {}, test.step, "instance-1"};
            };
            const auto response = router.route(
                {"POST",
                 "/ograf/v1/renderers/casparcg/target/graphicInstance/playAction",
                 R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"delta":1}})"});
            BOOST_REQUIRE_EQUAL(response.status, 200);
            const auto body = boost::json::parse(response.body).as_object();
            if (test.step) {
                BOOST_REQUIRE(body.contains("currentStep"));
                BOOST_TEST(body.at("currentStep").as_int64() == *test.step);
            } else {
                BOOST_TEST(!body.contains("currentStep"));
            }
        }
    }

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_graphic_summaries_expose_thumbnail_contract)
{
    const auto root = api_test_root();
    add_api_graphic(root,
                    "com.example.thumbnail-summary",
                    R"([{"file":"images/preview.png","resolution":{"width":640,"height":360}},{"file":"https://example.com/remote.webp"}])");

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");

    const auto response = router.route({"GET", "/ograf/v1/graphics", ""});
    BOOST_TEST(response.status == 200);
    const auto  document = boost::json::parse(response.body);
    const auto& graphics = document.as_object().at("graphics").as_array();
    BOOST_REQUIRE(graphics.size() == 1);
    const auto& thumbnails = graphics.front().as_object().at("thumbnails").as_array();
    BOOST_REQUIRE(thumbnails.size() == 2);
    BOOST_TEST(thumbnails[0].as_object().at("file").as_string() == "images/preview.png");
    BOOST_TEST(thumbnails[0].as_object().at("resolution").as_object().at("width").as_int64() == 640);
    BOOST_TEST(thumbnails[0].as_object().at("resolution").as_object().at("height").as_int64() == 360);
    BOOST_TEST(thumbnails[1].as_object().at("file").as_string() == "https://example.com/remote.webp");

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_graphic_named_thumbnail_is_not_shadowed_by_thumbnail_asset_route)
{
    const auto root = api_test_root();
    add_api_graphic(root, "thumbnail");

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");

    const auto response = router.route({"GET", "/ograf/v1/graphics/thumbnail", ""});
    BOOST_TEST(response.status == 200);
    BOOST_TEST(boost::json::parse(response.body).as_object().at("graphic").as_object().at("id").as_string() ==
               "thumbnail");

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_thumbnail_route_serves_supported_binary_formats)
{
    const auto root = api_test_root();
    add_api_graphic(root,
                    "com.example.thumbnails",
                    R"([{"file":"images/thumb + one.png"},{"file":"images/preview.jpg"},{"file":"images/preview.gif"},{"file":"images/preview.webp"}])");

    const auto png  = png_image("png-payload");
    const auto jpeg = std::string("\xff\xd8\xff\xe0\0jpeg", 9);
    const auto gif  = std::string("GIF89a\0gif", 10);
    const auto webp = std::string("RIFF\0\0\0\0WEBP\0webp", 17);
    write_binary_file(root / "images" / "thumb + one.png", png);
    write_binary_file(root / "images" / "preview.jpg", jpeg);
    write_binary_file(root / "images" / "preview.gif", gif);
    write_binary_file(root / "images" / "preview.webp", webp);

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");

    struct thumbnail_case
    {
        std::string target;
        std::string content_type;
        const std::string* body;
    };
    const std::array cases{
        thumbnail_case{"/ograf/v1/graphics/com.example.thumbnails/thumbnail?file=images%2Fthumb%20%2B%20one.png",
                       "image/png",
                       &png},
        thumbnail_case{"/ograf/v1/graphics/com.example.thumbnails/thumbnail?file=images%2Fthumb+%2B+one.png",
                       "image/png",
                       &png},
        thumbnail_case{"/ograf/v1/graphics/com.example.thumbnails/thumbnail?file=images%2Fpreview.jpg",
                       "image/jpeg",
                       &jpeg},
        thumbnail_case{"/ograf/v1/graphics/com.example.thumbnails/thumbnail?file=images%2Fpreview.gif",
                       "image/gif",
                       &gif},
        thumbnail_case{"/ograf/v1/graphics/com.example.thumbnails/thumbnail?file=images%2Fpreview.webp",
                       "image/webp",
                       &webp},
    };

    for (const auto& item : cases) {
        const auto response = router.route({"GET", item.target, ""});
        BOOST_TEST_CONTEXT(item.target)
        {
            BOOST_TEST(response.status == 200);
            BOOST_TEST(response.content_type == item.content_type);
            BOOST_TEST(response.body == *item.body);
        }
    }

    const auto literal_plus = router.route(
        {"GET", "/ograf/v1/graphics/com.example.thumbnails/thumbnail?file=images%2Fthumb%20+%20one.png", ""});
    BOOST_TEST(literal_plus.status == 200);
    BOOST_TEST(literal_plus.body == png);

    const auto first = router.route({"GET", cases.front().target, ""});
    BOOST_REQUIRE(response_header(first, "Cache-Control").has_value());
    BOOST_TEST(*response_header(first, "Cache-Control") == "private, max-age=300");
    BOOST_REQUIRE(response_header(first, "ETag").has_value());
    BOOST_REQUIRE(response_header(first, "Last-Modified").has_value());
    BOOST_REQUIRE(response_header(first, "X-Content-Type-Options").has_value());
    BOOST_TEST(*response_header(first, "X-Content-Type-Options") == "nosniff");

    const auto changed_png = png_image("a-longer-png-payload-for-cache-invalidation");
    write_binary_file(root / "images" / "thumb + one.png", changed_png);
    const auto changed = router.route({"GET", cases.front().target, ""});
    BOOST_TEST(changed.status == 200);
    BOOST_TEST(changed.body == changed_png);
    BOOST_REQUIRE(response_header(changed, "ETag").has_value());
    BOOST_TEST(*response_header(changed, "ETag") != *response_header(first, "ETag"));

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_thumbnail_route_decodes_declared_file_exactly_once)
{
    const auto        root = api_test_root();
    const std::string file = "images/literal%2F-\xC3\xA4.png";
    const auto thumbnails = boost::json::serialize(
        boost::json::array{boost::json::object{{"file", file}}});
    add_api_graphic(root, "com.example.thumbnail-percent", thumbnails);

    const auto image = png_image("literal-percent-and-unicode");
    write_binary_file(root / std::filesystem::u8path(file), image);

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");
    const auto response = router.route(
        {"GET",
         "/ograf/v1/graphics/com.example.thumbnail-percent/thumbnail?file="
         "images%2Fliteral%252F-%C3%A4.png",
         ""});

    BOOST_TEST(response.status == 200);
    BOOST_TEST(response.content_type == "image/png");
    BOOST_TEST(response.body == image);

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_router_serves_thumbnail_and_timestamps_from_long_package_path)
{
    const auto root    = api_test_root();
    auto       package = root;
    while (package.native().size() < 280) {
        package /= "regional-programme-graphics";
    }
    const auto native_package = caspar::extended_file_path(package);
    std::filesystem::create_directories(native_package);
    const std::string file = "images/preview-\xE6\x9D\xB1\xE4\xBA\xAC + %2F.png";
    const auto thumbnails = boost::json::serialize(boost::json::array{boost::json::object{{"file", file}}});
    add_api_graphic(native_package, "com.example.long-package", thumbnails);
    const auto image = png_image("long-path-thumbnail");
    write_binary_file(caspar::extended_file_path(package / std::filesystem::u8path(file)), image);

    caspar::ograf::manifest_registry registry(package);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");
    const std::string graphic_url = "/ograf/v1/graphics/com.example.long-package";
    const auto graphic = router.route({"GET", graphic_url, ""});
    const auto thumbnail = router.route({"GET", graphic_url + "/thumbnail?file=" + url_encode_query_value(file), ""});
    std::filesystem::remove_all(caspar::extended_file_path(root));

    BOOST_REQUIRE_EQUAL(graphic.status, 200);
    const auto metadata = boost::json::parse(graphic.body).as_object().at("metadata").as_object();
    BOOST_TEST(!metadata.at("createdAt").as_string().empty());
    BOOST_TEST(!metadata.at("updatedAt").as_string().empty());
    BOOST_REQUIRE_MESSAGE(thumbnail.status == 200, thumbnail.body);
    BOOST_TEST(thumbnail.content_type == "image/png");
    BOOST_TEST(thumbnail.body == image);
    BOOST_TEST(response_header(thumbnail, "Last-Modified").has_value());
}

BOOST_AUTO_TEST_CASE(api_thumbnail_route_enforces_inclusive_eight_mib_limit)
{
    constexpr std::size_t limit = 8U * 1024U * 1024U;
    const auto            root  = api_test_root();
    add_api_graphic(root,
                    "com.example.thumbnail-size-limit",
                    R"([{"file":"at-limit.png"},{"file":"over-limit.png"}])");
    write_binary_file(root / "at-limit.png", png_image_with_size(limit));
    write_binary_file(root / "over-limit.png", png_image_with_size(limit + 1));

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");
    const std::string prefix = "/ograf/v1/graphics/com.example.thumbnail-size-limit/thumbnail?file=";

    const auto accepted = router.route({"GET", prefix + "at-limit.png", ""});
    BOOST_TEST(accepted.status == 200);
    BOOST_TEST(accepted.content_type == "image/png");
    BOOST_TEST(accepted.body.size() == limit);

    const auto rejected = router.route({"GET", prefix + "over-limit.png", ""});
    BOOST_TEST(rejected.status == 400);
    BOOST_TEST(rejected.content_type == "application/json");

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_thumbnail_route_serves_declared_absolute_path_inside_template_root)
{
    const auto root          = api_test_root();
    const auto absolute_file = std::filesystem::absolute(root / "images" / "absolute.png").lexically_normal();
    const auto reference     = absolute_file.generic_string();
    const auto thumbnails = boost::json::serialize(boost::json::array{boost::json::object{{"file", reference}}});
    add_api_graphic(root, "com.example.absolute-thumbnail", thumbnails);

    const auto image = png_image("absolute-path");
    write_binary_file(absolute_file, image);

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");
    const auto response = router.route(
        {"GET",
         "/ograf/v1/graphics/com.example.absolute-thumbnail/thumbnail?file=" + url_encode_query_value(reference),
         ""});

    BOOST_TEST(response.status == 200);
    BOOST_TEST(response.content_type == "image/png");
    BOOST_TEST(response.body == image);

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_thumbnail_route_rejects_symlink_escape_when_supported)
{
    const auto root         = api_test_root();
    const auto outside_file = root.parent_path() / (root.filename().string() + "-outside.png");
    write_binary_file(outside_file, png_image("outside-template-root"));

    std::error_code symlink_error;
    std::filesystem::create_symlink(outside_file, root / "linked.png", symlink_error);
    if (symlink_error) {
        BOOST_TEST_MESSAGE("Skipping symlink escape test: " << symlink_error.message());
        BOOST_TEST(true);
        std::error_code cleanup_error;
        std::filesystem::remove_all(root, cleanup_error);
        std::filesystem::remove(outside_file, cleanup_error);
        return;
    }

    add_api_graphic(root, "com.example.symlink-thumbnail", R"([{"file":"linked.png"}])");
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");

    const auto response = router.route(
        {"GET", "/ograf/v1/graphics/com.example.symlink-thumbnail/thumbnail?file=linked.png", ""});
    BOOST_TEST(response.status == 400);
    BOOST_TEST(response.content_type == "application/json");

    std::filesystem::remove_all(root);
    std::filesystem::remove(outside_file);
}

BOOST_AUTO_TEST_CASE(api_thumbnail_route_returns_contract_errors_for_unsafe_or_invalid_references)
{
    const auto root = api_test_root();
    add_api_graphic(root,
                    "com.example.thumbnail-errors",
                    R"([{"file":"missing.png"},{"file":"../outside.png"},{"file":"https://example.com/thumb.png"},{"file":"//server/share/thumb.png"},{"file":"\\\\?\\C:\\thumb.png"},{"file":"note.txt"},{"file":"vorschau.\u6771\u4eac"},{"file":"bad.png"}])");
    write_binary_file(root / "secret.png", png_image("undeclared"));
    write_binary_file(root / "note.txt", "not an image");
    const std::string unicode_file = "vorschau.\xE6\x9D\xB1\xE4\xBA\xAC";
    write_binary_file(root / std::filesystem::u8path(unicode_file), png_image());
    write_binary_file(root / "bad.png", "not a png");

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");
    const std::string                prefix = "/ograf/v1/graphics/com.example.thumbnail-errors/thumbnail";

    const std::array<std::pair<std::string, unsigned int>, 12> cases{
        std::pair{prefix, 400U},
        std::pair{prefix + "?file=", 400U},
        std::pair{prefix + "?file=%", 400U},
        std::pair{"/ograf/v1/graphics/com.example.unknown/thumbnail?file=missing.png", 404U},
        std::pair{prefix + "?file=secret.png", 404U},
        std::pair{prefix + "?file=missing.png", 404U},
        std::pair{prefix + "?file=..%2Foutside.png", 400U},
        std::pair{prefix + "?file=https%3A%2F%2Fexample.com%2Fthumb.png", 400U},
        std::pair{prefix + "?file=%2F%2Fserver%2Fshare%2Fthumb.png", 400U},
        std::pair{prefix + "?file=%5C%5C%3F%5CC%3A%5Cthumb.png", 400U},
        std::pair{prefix + "?file=note.txt", 400U},
        std::pair{prefix + "?file=" + url_encode_query_value(unicode_file), 400U},
    };

    for (const auto& [target, expected_status] : cases) {
        const auto response = router.route({"GET", target, ""});
        BOOST_TEST_CONTEXT(target)
        {
            BOOST_TEST(response.status == expected_status);
            BOOST_TEST(response.content_type == "application/json");
            BOOST_TEST(boost::json::parse(response.body).as_object().at("status").as_int64() == expected_status);
        }
    }

    const auto invalid_signature = router.route({"GET", prefix + "?file=bad.png", ""});
    BOOST_TEST(invalid_signature.status == 400);
    const auto unsupported_method = router.route({"POST", prefix + "?file=missing.png", ""});
    BOOST_TEST(unsupported_method.status == 405);

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_reports_unavailable_renderer)
{
    const auto root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service service;
    service.ready = false;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");
    const auto result = router.route({"GET", "/ograf/v1/renderers/casparcg", ""});
    const auto response = boost::json::parse(result.body);
    BOOST_TEST(response.as_object().at("renderer").as_object().at("status").as_object().at("status").as_string()
               == "ERROR");
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_delete_defers_tombstone_while_graphic_is_in_use)
{
    const auto root = api_test_root();
    add_api_graphic(root, "com.example.delete", R"([{"file":"thumbnail.png"}])");
    write_binary_file(root / "thumbnail.png", png_image("delete-test"));

    caspar::ograf::manifest_registry registry(root);
    const auto                       graphic = registry.find_package("com.example.delete");
    BOOST_REQUIRE(graphic != nullptr);

    empty_graphics_service service;
    service.located.push_back({{1, 20}, {"instance-1", graphic, std::nullopt, std::nullopt}});
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");

    const auto thumbnail_target = "/ograf/v1/graphics/com.example.delete/thumbnail?file=thumbnail.png";
    graphic->lifetime->live_instances = 1;
    BOOST_TEST(router.route({"GET", thumbnail_target, ""}).status == 200);

    const auto response = router.route({"DELETE", "/ograf/v1/graphics/com.example.delete", ""});
    BOOST_TEST(response.status == 200);
    BOOST_TEST(!service.clear_called);
    BOOST_TEST(!service.last_forced_generation);
    BOOST_TEST(registry.find("com.example.delete") == nullptr);
    BOOST_TEST(has_tombstone(root));
    BOOST_TEST(router.route({"GET", thumbnail_target, ""}).status == 404);

    service.located.clear();
    graphic->lifetime->live_instances = 0;
    BOOST_TEST(registry.remove_unused_tombstone(graphic));
    BOOST_TEST(!has_tombstone(root));
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_clear_rejects_unknown_selector_fields_before_dispatch)
{
    const auto root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");
    const auto clear = [&](std::string body) {
        return router.route({"PUT", "/ograf/v1/renderers/casparcg/target/graphicInstance/clear", std::move(body)});
    };

    for (const auto& [field, body] : {
             std::pair{"graphicInstanceId", R"({"filters":[],"graphicInstanceId":"instance-1"})"},
             std::pair{"fitlers", R"({"fitlers":[{"graphicInstanceId":"instance-1"}],"filters":[]})"},
             std::pair{"metadata", R"({"filters":[{}],"metadata":{"requestId":"op-1"}})"}}) {
        const auto response = clear(body);
        BOOST_TEST(response.status == 400U);
        BOOST_TEST(response.body.find("Unknown Clear request field: " + std::string(field)) != std::string::npos);
        BOOST_TEST(!service.clear_called);
    }

    for (const auto* body : {
             R"({"filters":[{"graphicInstaceId":"instance-1"}]})",
             R"({"filters":[{"renderTarget":{"channel":1,"layer":20},"graphicInstaceId":"instance-1"}]})",
             R"({"filters":[{"graphicId":"example"},{"graphicInstaceId":"instance-1"}]})",
             R"({"filters":[{},{"graphicInstaceId":"instance-1"}]})"}) {
        const auto response = clear(body);
        BOOST_TEST(response.status == 400U);
        BOOST_TEST(response.body.find("graphicInstaceId") != std::string::npos);
        BOOST_TEST(!service.clear_called);
    }

    for (const auto* body : {
             R"({"filters":[{"renderTarget":{"channel":1,"layer":20,"cgLayer":2}}]})",
             R"({"filters":[{"graphicInstanceId":"instance-1"},{"renderTarget":{"channel":1,"layer":20,"cgLayer":2}}]})",
             R"({"filters":[{},{"renderTarget":{"channel":1,"layer":20,"cgLayer":2}}]})"}) {
        const auto response = clear(body);
        BOOST_TEST(response.status == 400U);
        BOOST_TEST(response.body.find("GraphicFilter.renderTarget selector: cgLayer") != std::string::npos);
        BOOST_TEST(!service.clear_called);
    }

    BOOST_TEST(clear(R"({"filters":[]})").status == 200U);
    BOOST_TEST(service.clear_called);
    BOOST_TEST(service.last_clear_filters.empty());

    service.clear_called = false;
    BOOST_TEST(clear(R"({"filters":[{}]})").status == 200U);
    BOOST_TEST(service.clear_called);
    BOOST_REQUIRE_EQUAL(service.last_clear_filters.size(), 1U);
    BOOST_CHECK(!service.last_clear_filters[0].target);
    BOOST_CHECK(!service.last_clear_filters[0].graphic_id);
    BOOST_CHECK(!service.last_clear_filters[0].graphic_instance_id);

    BOOST_TEST(clear(R"({"filters":[{"renderTarget":{"channel":1,"layer":20},"graphicId":"example","graphicInstanceId":"instance-1"},{"graphicId":"alternative"}]})").status == 200U);
    BOOST_REQUIRE_EQUAL(service.last_clear_filters.size(), 2U);
    const auto& first = service.last_clear_filters[0];
    BOOST_REQUIRE(first.target && first.graphic_id && first.graphic_instance_id);
    BOOST_TEST(first.target->channel == 1);
    BOOST_TEST(first.target->layer == 20);
    BOOST_TEST(*first.graphic_id == "example");
    BOOST_TEST(*first.graphic_instance_id == "instance-1");
    BOOST_REQUIRE(service.last_clear_filters[1].graphic_id);
    BOOST_TEST(*service.last_clear_filters[1].graphic_id == "alternative");

    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_force_delete_clears_instances_before_removing_tombstone)
{
    const auto root = api_test_root();
    add_api_graphic(root, "com.example.force-delete");

    caspar::ograf::manifest_registry registry(root);
    const auto                       graphic = registry.find_package("com.example.force-delete");
    BOOST_REQUIRE(graphic != nullptr);

    empty_graphics_service service;
    service.located.push_back({{1, 20}, {"instance-1", graphic, std::nullopt, std::nullopt}});
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");

    const auto response = router.route({"DELETE", "/ograf/v1/graphics/com.example.force-delete?force=true", ""});
    BOOST_TEST(response.status == 200);
    BOOST_TEST(!service.clear_called);
    BOOST_TEST(service.last_forced_generation == graphic);
    BOOST_TEST(service.located.empty());
    BOOST_TEST(!has_tombstone(root));
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_force_delete_keeps_the_revision_of_an_independent_sibling_manifest)
{
    const auto root = api_test_root();
    add_api_graphic(root, "shared-a");
    std::filesystem::rename(root / "graphic.ograf.json", root / "a.ograf.json");
    add_api_graphic(root, "shared-b");
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");
    const auto b = registry.find_package("shared-b");
    BOOST_REQUIRE(b);
    const std::string target = "/ograf/v1/graphics/shared-b";
    const auto tag = response_header(router.route({"GET", target, ""}), "ETag");
    BOOST_REQUIRE(tag);
    BOOST_TEST(router.route({"DELETE", "/ograf/v1/graphics/shared-a", ""}).status == 200);
    BOOST_CHECK(response_header(router.route({"GET", target, ""}), "ETag") == tag);
    BOOST_TEST(router.route({"DELETE", target + "?force=true", "", tag}).status == 200);
    BOOST_TEST(!service.clear_called);
    BOOST_REQUIRE(service.last_forced_generation);
    BOOST_TEST(service.last_forced_generation->lifetime == b->lifetime);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_force_delete_keeps_the_replacement_while_retrying_the_original_etag)
{
    const auto root = api_test_root();
    const std::string id = "com.example.replacement";
    add_api_graphic(root, id);
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");
    const auto path = "/ograf/v1/graphics/" + id;
    const auto force = path + "?force=true";
    const auto original = registry.find_package(id);
    BOOST_REQUIRE(original);
    original->lifetime->pending_loads = 1;
    const auto tag = response_header(router.route({"GET", path, ""}), "ETag");
    BOOST_REQUIRE(tag);
    const auto incomplete = router.route({"DELETE", force, "", tag});
    BOOST_TEST(incomplete.status == 500);
    BOOST_CHECK(response_header(incomplete, "ETag") == tag);
    BOOST_TEST(service.last_forced_generation == original);

    add_api_graphic(root, id);
    const auto replacement = registry.find_package(id);
    BOOST_REQUIRE(replacement);
    const auto replacement_tag = response_header(router.route({"GET", path, ""}), "ETag");
    BOOST_REQUIRE(replacement_tag);
    BOOST_TEST(*replacement_tag != *tag);
    service.last_forced_generation.reset();
    BOOST_TEST(router.route({"DELETE", force, "", "*"}).status == 400);
    BOOST_TEST(router.route({"DELETE", force, ""}).status == 409);
    BOOST_TEST(!service.last_forced_generation);
    original->lifetime->pending_loads = 0;
    BOOST_TEST(router.route({"DELETE", force, "", tag}).status == 200);
    BOOST_TEST(service.last_forced_generation == original);
    service.last_forced_generation.reset();
    BOOST_TEST(router.route({"DELETE", force, "", tag}).status == 412);
    BOOST_TEST(router.route({"DELETE", force, ""}).status == 409);
    BOOST_TEST(!service.last_forced_generation);
    BOOST_TEST(registry.find(id) == replacement);
    BOOST_TEST(router.route({"DELETE", force, "", replacement_tag}).status == 200);
    BOOST_TEST(service.last_forced_generation == replacement);
    BOOST_TEST(!service.clear_called);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_force_delete_reports_only_the_selected_package_cleanup)
{
    const auto root = api_test_root();
    const std::string stuck = "com.example.stuck";
    const auto stuck_path = "/ograf/v1/graphics/" + stuck;
    add_api_graphic(root, stuck);
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1");
    const auto stuck_tag = response_header(router.route({"GET", stuck_path, ""}), "ETag");
    BOOST_REQUIRE(stuck_tag);
    const auto selected = registry.tombstone_manifest(stuck, true);
    BOOST_REQUIRE(std::holds_alternative<caspar::ograf::manifest_tombstone>(selected));
    const auto& tombstone = std::get<caspar::ograf::manifest_tombstone>(selected);

    // A nonempty directory at the tombstone path makes unlink fail on both platforms.
    const auto backup = root / "tombstone-backup";
    std::filesystem::rename(tombstone.path, backup);
    write_binary_file(tombstone.path / "obstruction", "busy");
    const auto failed = router.route({"DELETE", stuck_path + "?force=true", "", stuck_tag});
    BOOST_TEST(failed.status == 500);
    BOOST_CHECK(response_header(failed, "ETag") == stuck_tag);

    add_api_graphic(root, "com.example.independent");
    const std::string independent_path = "/ograf/v1/graphics/com.example.independent";
    const auto independent_tag = response_header(router.route({"GET", independent_path, ""}), "ETag");
    BOOST_REQUIRE(independent_tag);
    BOOST_TEST(router.route({"DELETE", independent_path + "?force=true", "", independent_tag}).status == 200);
    BOOST_TEST(router.route({"GET", independent_path, ""}).status == 404);
    BOOST_TEST(registry.pending_deletions().size() == 1U);

    std::filesystem::remove(tombstone.path / "obstruction");
    std::filesystem::remove(tombstone.path);
    std::filesystem::rename(backup, tombstone.path);
    BOOST_TEST(router.route({"DELETE", stuck_path + "?force=true", "", stuck_tag}).status == 200);
    BOOST_TEST(registry.pending_deletions().empty());
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_routes_cover_pinned_openapi_snapshot)
{
    BOOST_TEST(openapi_operations(OGRAF_OPENAPI_SNAPSHOT) == pinned_openapi_operations());

    const auto snapshot = file_contents(OGRAF_OPENAPI_SNAPSHOT);
    const auto thumbnail_operation = text_section(
        snapshot,
        "  /graphics/{graphicId}/thumbnail:",
        "# ------------------ Renderers");
    BOOST_REQUIRE(!thumbnail_operation.empty());
    for (const auto content_type : {"image/png:", "image/jpeg:", "image/gif:", "image/webp:"}) {
        BOOST_TEST_CONTEXT(content_type)
        {
            BOOST_TEST(thumbnail_operation.find(content_type) != std::string::npos);
        }
    }
    for (const auto status : {"        200:", "        400:", "        404:", "        500:"}) {
        BOOST_TEST_CONTEXT(status)
        {
            BOOST_TEST(thumbnail_operation.find(status) != std::string::npos);
        }
    }

    const auto graphic_list_info = text_section(snapshot, "    GraphicListInfo:", "    GraphicMetadata:");
    BOOST_REQUIRE(!graphic_list_info.empty());
    BOOST_TEST(graphic_list_info.find("        thumbnails:") != std::string::npos);
    BOOST_TEST(graphic_list_info.find("$ref: \"#/components/schemas/GraphicThumbnail\"") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(api_control_routes_map_openapi_requests_to_graphics_service)
{
    const auto                       root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    caspar::protocol::ograf::router  router(registry, service, "/ograf/v1");

    const auto load = router.route(
        {"POST",
         "/ograf/v1/renderers/casparcg/target/graphicInstance/load",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicId":"simple","params":{"data":{"name":"Ada"}}})"});
    BOOST_TEST(load.status == 200);
    BOOST_TEST(service.last_operation == "load");
    BOOST_TEST(service.last_target.channel == 1);
    BOOST_TEST(service.last_target.layer == 20);
    BOOST_TEST(service.last_id == "simple");
    BOOST_TEST(service.last_data.as_object().at("name").as_string() == "Ada");
    BOOST_TEST(boost::json::parse(load.body).as_object().at("graphicInstanceId").as_string() == "loaded-instance");

    const auto play = router.route(
        {"POST",
         "/ograf/v1/renderers/casparcg/target/graphicInstance/playAction",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"goto":2,"skipAnimation":true}})"});
    BOOST_TEST(play.status == 200);
    BOOST_TEST(service.last_operation == "play");
    BOOST_TEST(service.last_params.at("goto").as_int64() == 2);
    BOOST_TEST(service.last_params.at("skipAnimation").as_bool());

    const auto update = router.route(
        {"POST",
         "/ograf/v1/renderers/casparcg/target/graphicInstance/updateAction",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"data":{"name":"Grace"},"skipAnimation":true}})"});
    BOOST_TEST(update.status == 200);
    BOOST_TEST(service.last_operation == "update");
    BOOST_TEST(service.last_params.at("data").as_object().at("name").as_string() == "Grace");

    const auto stop = router.route(
        {"POST",
         "/ograf/v1/renderers/casparcg/target/graphicInstance/stopAction",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"skipAnimation":true}})"});
    BOOST_TEST(stop.status == 200);
    BOOST_TEST(service.last_operation == "stop");
    BOOST_TEST(service.last_params.at("skipAnimation").as_bool());

    const auto custom = router.route(
        {"POST",
         "/ograf/v1/renderers/casparcg/target/graphicInstance/customActions/highlight",
         R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"payload":{"color":"red"},"skipAnimation":false}})"});
    BOOST_TEST(custom.status == 200);
    BOOST_TEST(service.last_operation == "custom");
    BOOST_TEST(service.last_params.at("id").as_string() == "highlight");
    BOOST_TEST(service.last_params.at("payload").as_object().at("color").as_string() == "red");

    const auto clear =
        router.route({"PUT",
                      "/ograf/v1/renderers/casparcg/target/graphicInstance/clear",
                      R"({"filters":[{"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1"}]})"});
    BOOST_TEST(clear.status == 200);
    BOOST_TEST(service.clear_called);

    std::filesystem::remove_all(root);
}

// Loopback transport tests.
BOOST_AUTO_TEST_CASE(api_http_server_serves_router_over_loopback_with_cors)
{
    namespace asio  = boost::asio;
    namespace beast = boost::beast;
    namespace http  = beast::http;
    using tcp       = asio::ip::tcp;

    const auto                           root = api_test_root();
    caspar::ograf::manifest_registry     registry(root);
    empty_graphics_service               service;
    caspar::protocol::ograf::router      router(registry, service, "/ograf/v1", "test-version");
    caspar::protocol::ograf::http_server server(router, caspar::protocol::ograf::http_server_config{"127.0.0.1", 0});

    asio::io_context  context;
    beast::tcp_stream stream(context);
    stream.connect({asio::ip::make_address("127.0.0.1"), server.port()});

    http::request<http::string_body> request{http::verb::get, "/ograf/v1/", 11};
    request.set(http::field::host, "127.0.0.1");
    http::write(stream, request);

    beast::flat_buffer                buffer;
    http::response<http::string_body> response;
    http::read(stream, buffer, response);

    BOOST_TEST(response.result_int() == 200);
    BOOST_TEST(response[http::field::access_control_allow_origin].empty());
    BOOST_TEST(boost::json::parse(response.body()).as_object().at("version").as_string() == "test-version");

    boost::system::error_code ignored;
    stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_http_server_serves_thumbnail_binary_headers_and_cors)
{
    namespace asio  = boost::asio;
    namespace beast = boost::beast;
    namespace http  = beast::http;
    using tcp       = asio::ip::tcp;

    const auto root = api_test_root();
    add_api_graphic(root, "com.example.http-thumbnail", R"([{"file":"images/thumb + one.png"}])");
    const auto image = png_image("http-binary-payload");
    write_binary_file(root / "images" / "thumb + one.png", image);

    caspar::ograf::manifest_registry     registry(root);
    empty_graphics_service               service;
    caspar::protocol::ograf::router      router(registry, service, "/ograf/v1", "test-version");
    caspar::protocol::ograf::http_server server(router, caspar::protocol::ograf::http_server_config{"127.0.0.1", 0});

    asio::io_context  context;
    beast::tcp_stream stream(context);
    stream.connect({asio::ip::make_address("127.0.0.1"), server.port()});

    http::request<http::string_body> request{
        http::verb::get,
        "/ograf/v1/graphics/com.example.http-thumbnail/thumbnail?file=images%2Fthumb%20%2B%20one.png",
        11};
    request.set(http::field::host, "127.0.0.1");
    http::write(stream, request);

    beast::flat_buffer                buffer;
    http::response<http::string_body> response;
    http::read(stream, buffer, response);

    BOOST_TEST(response.result_int() == 200);
    BOOST_TEST(response[http::field::content_type] == "image/png");
    BOOST_TEST(response[http::field::content_length] == std::to_string(image.size()));
    BOOST_TEST(response[http::field::access_control_allow_origin].empty());
    BOOST_TEST(response[http::field::cache_control] == "private, max-age=300");
    BOOST_TEST(!response[http::field::etag].empty());
    BOOST_TEST(!response[http::field::last_modified].empty());
    BOOST_TEST(response["X-Content-Type-Options"] == "nosniff");
    BOOST_TEST(response.body() == image);

    boost::system::error_code ignored;
    stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_http_server_rejects_oversized_bodies_with_problem_response)
{
    namespace asio  = boost::asio;
    namespace beast = boost::beast;
    namespace http  = beast::http;
    using tcp       = asio::ip::tcp;

    const auto                           root = api_test_root();
    caspar::ograf::manifest_registry     registry(root);
    empty_graphics_service               service;
    caspar::protocol::ograf::router      router(registry, service, "/ograf/v1", "test-version");
    caspar::protocol::ograf::http_server server(router, caspar::protocol::ograf::http_server_config{"127.0.0.1", 0});

    asio::io_context  context;
    beast::tcp_stream stream(context);
    stream.connect({asio::ip::make_address("127.0.0.1"), server.port()});

    const std::string target = "/ograf/v1/renderers/casparcg/target/graphicInstance/load";
    const std::string request = "POST " + target + " HTTP/1.1\r\n"
                                "Host: 127.0.0.1\r\n"
                                "Content-Type: application/json\r\n"
                                "Content-Length: 4194305\r\n\r\n";
    asio::write(stream.socket(), asio::buffer(request));

    beast::flat_buffer                buffer;
    http::response<http::string_body> response;
    http::read(stream, buffer, response);

    BOOST_TEST(response.result_int() == 413);
    BOOST_TEST(response[http::field::content_type] == "application/json");
    BOOST_TEST(response[http::field::access_control_allow_origin].empty());
    const auto problem = boost::json::parse(response.body()).as_object();
    BOOST_TEST(problem.at("title").as_string() == "Payload Too Large");
    BOOST_TEST(problem.at("status").as_int64() == 413);
    BOOST_TEST(problem.at("instance").as_string() == target);

    boost::system::error_code ignored;
    stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_http_server_serves_independent_actions_concurrently)
{
    namespace asio  = boost::asio;
    namespace beast = boost::beast;
    namespace http  = beast::http;

    const auto                           root = api_test_root();
    caspar::ograf::manifest_registry     registry(root);
    empty_graphics_service               service;
    caspar::protocol::ograf::router      router(registry, service, "/ograf/v1", "test-version");
    caspar::protocol::ograf::http_server server(router, caspar::protocol::ograf::http_server_config{"127.0.0.1", 0});

    std::mutex              mutex;
    std::condition_variable entered;
    int                     active     = 0;
    bool                    concurrent = false;
    service.play_override = [&] {
        std::unique_lock lock(mutex);
        ++active;
        if (active == 2) {
            concurrent = true;
            entered.notify_all();
        }
        entered.wait_for(lock, std::chrono::seconds(2), [&] { return concurrent; });
        --active;
        return caspar::ograf::action_result{200, "OK", {}, 0, "instance-1"};
    };

    const auto send_play = [port = server.port()] {
        asio::io_context  context;
        beast::tcp_stream stream(context);
        stream.connect({asio::ip::make_address("127.0.0.1"), port});

        http::request<http::string_body> request{
            http::verb::post,
            "/ograf/v1/renderers/casparcg/target/graphicInstance/playAction",
            11};
        request.set(http::field::host, "127.0.0.1");
        request.set(http::field::content_type, "application/json");
        request.body() = R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"delta":1}})";
        request.prepare_payload();
        http::write(stream, request);

        beast::flat_buffer                buffer;
        http::response<http::string_body> response;
        http::read(stream, buffer, response);
        return response.result_int();
    };

    auto first  = std::async(std::launch::async, send_play);
    auto second = std::async(std::launch::async, send_play);

    BOOST_TEST(first.get() == 200);
    BOOST_TEST(second.get() == 200);
    BOOST_TEST(concurrent);

    std::filesystem::remove_all(root);
}

namespace {

namespace asio = boost::asio;
namespace http = boost::beast::http;
using tcp = asio::ip::tcp;

class action_gate
{
  public:
    void hold()
    {
        std::unique_lock lock(mutex_);
        ++calls_;
        changed_.notify_all();
        if (!changed_.wait_for(lock, std::chrono::seconds(15), [&] { return released_; }))
            throw std::runtime_error("Test did not release the pending action");
        ++completions_;
    }

    bool wait_for_calls(unsigned count)
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(5), [&] { return calls_ >= count; });
    }

    void release()
    {
        std::lock_guard lock(mutex_);
        released_ = true;
        changed_.notify_all();
    }

    unsigned completions()
    {
        std::lock_guard lock(mutex_);
        return completions_;
    }

  private:
    std::mutex              mutex_;
    std::condition_variable changed_;
    unsigned                calls_ = 0;
    unsigned                completions_ = 0;
    bool                    released_ = false;
};

class held_graphics_service final : public empty_graphics_service
{
  public:
    action_gate plays;
    action_gate stops;
    action_gate clears;

    caspar::ograf::action_result play(caspar::ograf::render_target, const std::string& id, boost::json::object) override
    {
        plays.hold();
        return {200, "OK", {}, 1, id};
    }

    caspar::ograf::action_result stop(caspar::ograf::render_target, const std::string& id, boost::json::object) override
    {
        stops.hold();
        return {200, "OK", {}, {}, id};
    }

    std::vector<caspar::ograf::located_instance> clear(const std::vector<caspar::ograf::graphic_filter>&) override
    {
        clears.hold();
        return {};
    }
};

tcp::socket send_loopback_request(asio::io_context& io, const std::uint16_t port, const http::verb method,
                                  const std::string& path, const std::string& body = {})
{
    tcp::socket socket(io);
    socket.connect({asio::ip::address_v4::loopback(), port});
    http::request<http::string_body> request(method, path, 11);
    request.set(http::field::host, "127.0.0.1");
    request.set(http::field::content_type, "application/json");
    request.body() = body;
    request.prepare_payload();
    http::write(socket, request);
    return socket;
}

http::response<http::string_body> read_loopback_response(tcp::socket& socket)
{
    boost::beast::flat_buffer         buffer;
    http::response<http::string_body> response;
    http::read(socket, buffer, response);
    return response;
}

bool closes_without_data(tcp::socket& socket)
{
    socket.non_blocking(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    std::array<char, 1> byte{};
    while (std::chrono::steady_clock::now() < deadline) {
        boost::system::error_code error;
        if (socket.read_some(asio::buffer(byte), error) != 0) return false;
        if (error != asio::error::would_block && error != asio::error::try_again) {
            return error == asio::error::eof || error == asio::error::connection_reset ||
                   error == asio::error::connection_aborted;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return false;
}

bool refuses_request(asio::io_context& io, const tcp::endpoint& endpoint)
{
    tcp::socket socket(io);
    socket.connect(endpoint);
    constexpr std::string_view request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    boost::system::error_code error;
    asio::write(socket, asio::buffer(request), error);
    return error == asio::error::connection_reset || error == asio::error::broken_pipe ||
           error == asio::error::connection_aborted || (!error && closes_without_data(socket));
}

const std::string held_action_body = R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"on-air","params":{}})";

} // namespace

BOOST_AUTO_TEST_CASE(api_http_reserves_stop_clear_and_status_under_saturation)
{
    const auto                        root = api_test_root();
    caspar::ograf::manifest_registry  registry(root);
    held_graphics_service             service;
    caspar::protocol::ograf::router   router(registry, service, "/control/v2/");
    caspar::protocol::ograf::http_server server(router, {"127.0.0.1", 0});
    asio::io_context io;
    const auto send = [&](http::verb method, const std::string& path, const std::string& body = {}) {
        return send_loopback_request(io, server.port(), method, path, body);
    };
    const std::string renderer = "/control/v2/renderers/%63asparcg";
    const std::string actions = renderer + "/target/graphicInstance/";
    std::vector<tcp::socket> plays;
    for (int i = 0; i < 4; ++i) plays.push_back(send(http::verb::post, actions + "playAction", held_action_body));
    BOOST_REQUIRE(service.plays.wait_for_calls(4));

    const auto expect_busy = [](tcp::socket socket) {
        const auto response = read_loopback_response(socket);
        BOOST_REQUIRE_EQUAL(response.result_int(), 500U);
        const auto problem = boost::json::parse(response.body()).as_object();
        BOOST_TEST(problem.at("type").as_string() == "urn:casparcg:ograf:request-capacity");
        BOOST_TEST(problem.at("status").as_int64() == 500);
    };
    expect_busy(send(http::verb::post, actions + "playAction", held_action_body));
    using caspar::protocol::ograf::request_class;
    BOOST_CHECK(router.classify({"PUT", actions + "stopAction", held_action_body}) == request_class::normal);
    BOOST_CHECK(router.classify({"POST", "/control/v20/renderers/casparcg/target/graphicInstance/stopAction", held_action_body})
                == request_class::normal);

    auto stop = send(http::verb::post, actions + "stopAction", held_action_body);
    BOOST_REQUIRE(service.stops.wait_for_calls(1));
    auto clear = send(http::verb::put, actions + "clear", R"({"filters":[]})");
    BOOST_REQUIRE(service.clears.wait_for_calls(1));
    expect_busy(send(http::verb::post, actions + "stopAction", held_action_body));
    expect_busy(send(http::verb::put, actions + "clear", R"({"filters":[]})"));
    auto status = send(http::verb::get, renderer);
    BOOST_TEST(read_loopback_response(status).result_int() == 200U);

    service.stops.release();
    service.clears.release();
    BOOST_TEST(read_loopback_response(stop).result_int() == 200U);
    BOOST_TEST(read_loopback_response(clear).result_int() == 200U);
    BOOST_TEST(service.plays.completions() == 0U);
    service.plays.release();
    for (auto& play : plays) BOOST_TEST(read_loopback_response(play).result_int() == 200U);
    BOOST_TEST(service.plays.completions() == 4U);
    BOOST_TEST(service.stops.completions() == 1U);
    BOOST_TEST(service.clears.completions() == 1U);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_http_shutdown_closes_admission_and_drains_disconnected_actions)
{
    const auto root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    held_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/");
    auto server = std::make_unique<caspar::protocol::ograf::http_server>(
        router, caspar::protocol::ograf::http_server_config{"127.0.0.1", 0});
    const auto port = server->port();
    const tcp::endpoint endpoint(asio::ip::address_v4::loopback(), port);
    asio::io_context io;
    tcp::socket partial(io);
    partial.connect(endpoint);
    asio::write(partial, asio::buffer(std::string("GET / HTTP/1.1\r\n")));
    const std::string action = "/renderers/casparcg/target/graphicInstance/playAction";
    auto disconnected = send_loopback_request(io, port, http::verb::post, action, held_action_body);
    auto connected = send_loopback_request(io, port, http::verb::post, action, held_action_body);
    BOOST_REQUIRE(service.plays.wait_for_calls(2));
    disconnected.close();

    auto shutdown = std::async(std::launch::async, [&] { server.reset(); });
    boost::system::error_code error;
    std::array<char, 1> byte{};
    BOOST_TEST(partial.read_some(asio::buffer(byte), error) == 0U);
    BOOST_TEST(static_cast<bool>(error));
    tcp::socket newcomer(io);
    newcomer.connect(endpoint, error);
    BOOST_TEST(error == asio::error::connection_refused);
    BOOST_CHECK(shutdown.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);

    service.plays.release();
    const auto reply = read_loopback_response(connected);
    BOOST_REQUIRE_EQUAL(reply.result_int(), 200U);
    BOOST_TEST(boost::json::parse(reply.body()).as_object().at("graphicInstanceId").as_string() == "on-air");
    shutdown.get();
    BOOST_TEST(service.plays.completions() == 2U);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_http_limits_open_sessions_and_times_out_incomplete_reads)
{
    const auto root = api_test_root();
    caspar::ograf::manifest_registry registry(root);
    held_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/");
    caspar::protocol::ograf::http_server_config config{"127.0.0.1", 0};
    config.max_sessions = 1;
    config.socket_timeout = std::chrono::milliseconds(750);
    caspar::protocol::ograf::http_server server(router, config);
    asio::io_context io;
    const tcp::endpoint endpoint(asio::ip::address_v4::loopback(), server.port());

    auto active = send_loopback_request(io, server.port(), http::verb::post,
                                        "/renderers/casparcg/target/graphicInstance/playAction", held_action_body);
    BOOST_REQUIRE(service.plays.wait_for_calls(1));
    const bool refused = refuses_request(io, endpoint);
    service.plays.release();
    BOOST_TEST(refused);
    BOOST_TEST(read_loopback_response(active).result_int() == 200U);
    BOOST_REQUIRE(closes_without_data(active));

    tcp::socket partial(io);
    partial.connect(endpoint);
    asio::write(partial, asio::buffer(std::string("GET / HTTP/1.1\r\n")));
    BOOST_REQUIRE(closes_without_data(partial));
    auto recovered = send_loopback_request(io, server.port(), http::verb::get, "/");
    BOOST_TEST(read_loopback_response(recovered).result_int() == 200U);
    std::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_CASE(api_http_times_out_a_slow_thumbnail_write)
{
    constexpr std::size_t thumbnail_size = 8U * 1024U * 1024U;
    const auto root = api_test_root();
    add_api_graphic(root, "com.example.slow-reader", R"([{"file":"thumbnail.png"}])");
    write_binary_file(root / "thumbnail.png", png_image_with_size(thumbnail_size));
    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service service;
    caspar::protocol::ograf::router router(registry, service, "/");
    caspar::protocol::ograf::http_server_config config{"127.0.0.1", 0};
    config.max_sessions = 1;
    config.socket_timeout = std::chrono::seconds(2);
    // Keep an unread response pending even when Windows buffers large loopback writes.
    config.socket_send_buffer_bytes = 0;
    caspar::protocol::ograf::http_server server(router, config);

    asio::io_context io;
    const tcp::endpoint endpoint(asio::ip::address_v4::loopback(), server.port());
    tcp::socket slow_reader(io);
    slow_reader.open(tcp::v4());
    slow_reader.set_option(asio::socket_base::receive_buffer_size(1024));
    slow_reader.connect(endpoint);
    http::request<http::string_body> request(http::verb::get,
                                             "/graphics/com.example.slow-reader/thumbnail?file=thumbnail.png", 11);
    request.set(http::field::host, "localhost");
    http::write(slow_reader, request);
    boost::beast::flat_buffer pending;
    http::response_parser<http::string_body> response;
    http::read_header(slow_reader, pending, response);
    BOOST_REQUIRE_EQUAL(response.get().result_int(), 200U);
    BOOST_REQUIRE(response.content_length());
    BOOST_TEST(*response.content_length() == thumbnail_size);
    BOOST_REQUIRE(refuses_request(io, endpoint));

    // Keep the receiver open and leave the body unread while the session expires.
    bool recovered = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!recovered && std::chrono::steady_clock::now() < deadline) {
        try {
            auto probe = send_loopback_request(io, server.port(), http::verb::get, "/");
            recovered = read_loopback_response(probe).result_int() == 200U;
        } catch (const boost::system::system_error&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }
    BOOST_TEST(recovered);
    std::filesystem::remove_all(root);
}

// Pinned OpenAPI request and response capture.
BOOST_AUTO_TEST_CASE(api_openapi_contract_capture)
{
    const auto* output_path = std::getenv("OGRAF_OPENAPI_CAPTURE");
    if (output_path == nullptr || *output_path == '\0') {
        return; // The dedicated CTest fixture supplies the capture destination.
    }

    const auto root = api_test_root();
    add_api_graphic(root, "com.example.contract", R"([{"file":"thumbnail.png"}])");
    write_binary_file(root / "thumbnail.png", png_image("contract"));

    caspar::ograf::manifest_registry registry(root);
    empty_graphics_service           service;
    service.target_available = true;
    caspar::protocol::ograf::router router(registry, service, "/ograf/v1", "contract-test");
    boost::json::array records;

    const auto capture = [&](const std::string& method,
                             const std::string& operation_path,
                             const std::string& target,
                             const std::string& body = {}) {
        const auto response = router.route({method, target, body});
        boost::json::object record{
            {"method", method},
            {"path", operation_path},
            {"status", response.status},
            {"contentType", response.content_type},
            {"transport", "router"},
        };
        if (!body.empty() && response.status < 300) record["requestBody"] = boost::json::parse(body);
        if (response.content_type == "application/json") {
            record["body"] = boost::json::parse(response.body);
        } else {
            record["bodyLength"] = response.body.size();
        }
        records.emplace_back(std::move(record));
    };

    const std::string prefix = "/ograf/v1/renderers/casparcg";
    const std::string action_body =
        R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{}})";
    capture("GET", "/", "/ograf/v1/");
    capture("GET", "/graphics", "/ograf/v1/graphics");
    capture("GET", "/graphics/{graphicId}", "/ograf/v1/graphics/com.example.contract");
    capture("GET", "/graphics/{graphicId}/thumbnail",
            "/ograf/v1/graphics/com.example.contract/thumbnail?file=thumbnail.png");
    capture("GET", "/renderers", "/ograf/v1/renderers");
    capture("GET", "/renderers/{rendererId}", prefix);
    capture("GET", "/renderers/{rendererId}/target",
            prefix + "/target?renderTarget=%7B%22channel%22%3A1%2C%22layer%22%3A20%7D");
    capture("POST", "/renderers/{rendererId}/customActions/{customActionId}",
            prefix + "/customActions/unsupported", "{}");
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/load",
            prefix + "/target/graphicInstance/load",
            R"({"renderTarget":{"channel":1,"layer":20},"graphicId":"com.example.contract","params":{"data":{}}})");
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/playAction",
            prefix + "/target/graphicInstance/playAction", action_body);
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/updateAction",
            prefix + "/target/graphicInstance/updateAction",
            R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"data":{}}})");
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/stopAction",
            prefix + "/target/graphicInstance/stopAction", action_body);
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/customActions/{customActionId}",
            prefix + "/target/graphicInstance/customActions/highlight",
            R"({"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"instance-1","params":{"payload":null}})");
    capture("PUT", "/renderers/{rendererId}/target/graphicInstance/clear",
            prefix + "/target/graphicInstance/clear", R"({"filters":[]})");
    capture("GET", "/graphics/{graphicId}/thumbnail",
            "/ograf/v1/graphics/com.example.contract/thumbnail");

    action_gate held;
    caspar::protocol::ograf::http_server server(router, {"127.0.0.1", 0});
    asio::io_context context;
    const auto capture_http = [&](tcp::socket socket, const std::string& method, const std::string& path) {
        const auto response = read_loopback_response(socket);
        records.emplace_back(boost::json::object{
            {"method", method}, {"path", path}, {"status", response.result_int()},
            {"contentType", std::string(response[http::field::content_type])}, {"transport", "http"},
            {"body", boost::json::parse(response.body())},
        });
        return response.result_int();
    };
    capture_http(send_loopback_request(context, server.port(), http::verb::get, "/ograf/v1/"), "GET", "/");
    service.play_override = [&] {
        held.hold();
        return caspar::ograf::action_result{200, "OK", {}, 1, "instance-1"};
    };
    const auto send_play = [&] {
        return send_loopback_request(context, server.port(), http::verb::post,
                                     prefix + "/target/graphicInstance/playAction", action_body);
    };
    std::vector<tcp::socket> plays;
    for (int i = 0; i < 4; ++i) plays.push_back(send_play());
    BOOST_REQUIRE(held.wait_for_calls(4));
    BOOST_TEST(capture_http(send_play(), "POST", "/renderers/{rendererId}/target/graphicInstance/playAction") == 500U);
    held.release();
    for (auto& play : plays) BOOST_TEST(read_loopback_response(play).result_int() == 200U);

    service.play_override = []() -> caspar::ograf::action_result {
        throw caspar::ograf::graphic_exception("Graphic rejected its promise");
    };
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/playAction",
            prefix + "/target/graphicInstance/playAction", action_body);
    service.play_override = []() -> caspar::ograf::action_result {
        throw caspar::ograf::bridge_timeout("Renderer action timed out");
    };
    capture("POST", "/renderers/{rendererId}/target/graphicInstance/playAction",
            prefix + "/target/graphicInstance/playAction", action_body);
    service.play_override = []() -> caspar::ograf::action_result {
        throw caspar::ograf::bridge_error("Renderer bridge closed");
    };
    const auto closed = router.route({"POST", prefix + "/target/graphicInstance/playAction", action_body});
    BOOST_TEST(closed.status == 500U);
    BOOST_TEST(boost::json::parse(closed.body).as_object().at("detail").as_string() == "Renderer bridge closed");

    capture("DELETE", "/graphics/{graphicId}", "/ograf/v1/graphics/com.example.contract");

    std::ofstream output(output_path, std::ios::binary);
    BOOST_REQUIRE(output.good());
    output << boost::json::serialize(records);
    output.close();
    BOOST_REQUIRE(output.good());
    std::filesystem::remove_all(root);
}
