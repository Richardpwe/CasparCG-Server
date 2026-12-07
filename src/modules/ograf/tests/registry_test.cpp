#include <boost/test/unit_test.hpp>

#include <common/os/extended_path.h>
#include <modules/ograf/manifest/registry.h>
#include <modules/ograf/manifest/schema_validator.h>

#ifdef _WIN32
#include <common/os/windows/windows.h>
#endif

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

bool create_manifest_symlink(const std::filesystem::path& target, const std::filesystem::path& link)
{
    std::error_code error;
    std::filesystem::create_symlink(target, link, error);
#ifdef _WIN32
    if (error == std::error_code(ERROR_PRIVILEGE_NOT_HELD, std::system_category()) ||
        error == std::error_code(ERROR_NOT_SUPPORTED, std::system_category())) {
        BOOST_TEST_MESSAGE("Symbolic link creation unavailable: " << error.message());
        return false;
    }
#endif
    BOOST_REQUIRE_MESSAGE(!error, error.message());
    return true;
}

class registry_fixture
{
    static std::atomic_uint counter_;

  public:
    std::filesystem::path root;

    registry_fixture()
        : root(std::filesystem::temp_directory_path() /
               ("casparcg-ograf-registry-" + std::to_string(++counter_)))
    {
        std::filesystem::create_directories(root);
    }

    ~registry_fixture()
    {
        std::error_code error;
        std::filesystem::remove_all(caspar::extended_file_path(root), error);
    }

    static void write(const std::filesystem::path& path, const std::string& contents)
    {
        const auto native = caspar::extended_file_path(path);
        std::filesystem::create_directories(native.parent_path());
        std::ofstream stream(native, std::ios::binary);
        stream << contents;
    }

    void add_graphic(const std::string& directory,
                     const std::string& manifest_name,
                     const std::string& id) const
    {
        const auto graphic = root / directory;
        write(graphic / "graphic.mjs", "export default class Graphic extends HTMLElement {}");
        write(graphic / manifest_name,
              R"({"$schema":")" + std::string(caspar::ograf::GRAPHICS_SCHEMA_V1) + R"(",)"
                  R"("id":")" + id + R"(",)"
                  R"("name":"Registry test",)"
                  R"("main":"graphic.mjs",)"
                  R"("supportsRealTime":true,)"
                  R"("supportsNonRealTime":false})");
    }
};

std::atomic_uint registry_fixture::counter_ = 0;

std::string long_graphic_directory()
{
    const std::string component(90, 'a');
    return component + "/" + component + "/" + component;
}

} // namespace

#ifdef _WIN32
BOOST_AUTO_TEST_CASE(extended_file_paths_preserve_drive_and_unc_names)
{
    using namespace caspar;
    const std::filesystem::path drive = LR"(C:\graphics\main.mjs)";
    const std::filesystem::path unc   = LR"(\\server\share\main.mjs)";
    BOOST_CHECK(extended_file_path(drive) == LR"(\\?\C:\graphics\main.mjs)");
    BOOST_CHECK(extended_file_path(LR"(\\server\share\lib\..\main.mjs)") == LR"(\\?\UNC\server\share\main.mjs)");
    BOOST_CHECK(ordinary_file_path(extended_file_path(drive)) == drive);
    BOOST_CHECK(ordinary_file_path(extended_file_path(unc)) == unc);
    BOOST_CHECK(extended_file_path(extended_file_path(unc)) == extended_file_path(unc));
}

BOOST_AUTO_TEST_CASE(windows_path_lookup_ignores_linked_manifest_aliases)
{
    registry_fixture fixture;
    fixture.add_graphic("package", "graphic.ograf.json", "com.example.regular");
    if (!create_manifest_symlink("graphic.ograf.json", fixture.root / "package" / "alias.ograf.json")) return;
    std::filesystem::create_directory_symlink("package", fixture.root / "linked-directory");

    caspar::ograf::manifest_registry registry(fixture.root);
    const auto graphic = registry.find("com.example.regular");
    BOOST_REQUIRE(graphic);
    BOOST_CHECK(registry.find("package/graphic.ograf.json") == graphic);
    BOOST_TEST(registry.find("package/alias.ograf.json") == nullptr);
    BOOST_TEST(registry.find("package/alias") == nullptr);
    BOOST_TEST(registry.find("linked-directory/graphic.ograf.json") == nullptr);
}

BOOST_AUTO_TEST_CASE(manifest_lookup_follows_windows_unicode_case_rules_on_long_paths)
{
    registry_fixture fixture;
    const auto directory = long_graphic_directory();
    fixture.add_graphic(directory, "graphic.ograf.json", "com.example.windows-case");
    const auto original = caspar::extended_file_path(fixture.root / directory / "graphic.ograf.json");
    const auto name = std::filesystem::path(L"B\u00FChne.ograf.json");
    const auto destination = caspar::extended_file_path(fixture.root / directory / name);
    std::filesystem::rename(original, destination);

    const auto query = (std::filesystem::path(directory) / L"B\u00DCHNE.OGRAF.JSON").generic_u8string();
    BOOST_REQUIRE_GT(destination.native().size(), 260u);
    caspar::ograf::manifest_registry registry(fixture.root);
    const auto graphic = registry.find("com.example.windows-case");
    BOOST_REQUIRE(graphic);
    BOOST_CHECK(registry.find(std::string(query.begin(), query.end())) == graphic);

    const auto stem_query = (std::filesystem::path(directory) / L"B\u00DCHNE").generic_u8string();
    BOOST_CHECK(registry.find(std::string(stem_query.begin(), stem_query.end())) == graphic);
}
#endif

BOOST_AUTO_TEST_CASE(discover_deeply_nested_manifest_with_ordinary_metadata_paths)
{
    registry_fixture fixture;
    const auto directory = long_graphic_directory();
    fixture.add_graphic(directory, "lower-third.ograf.json", "com.example.deep");
    const auto path = fixture.root / directory / "lower-third.ograf.json";
    BOOST_REQUIRE_GT(path.native().size(), 260u);
    caspar::ograf::manifest_registry registry(fixture.root);
    const auto graphic = registry.find("com.example.deep");
    BOOST_REQUIRE(graphic);
    BOOST_CHECK(graphic->manifest_path == path);
    const auto expected_main = caspar::ordinary_file_path(
        std::filesystem::canonical(caspar::extended_file_path(path.parent_path() / "graphic.mjs")));
    BOOST_TEST(graphic->main_path == expected_main);
    BOOST_CHECK(registry.find(directory + "/lower-third") == graphic);
    BOOST_CHECK(registry.errors().empty());
}

BOOST_AUTO_TEST_CASE(scan_manifests_recursively_by_id_and_path)
{
    registry_fixture fixture;
    fixture.add_graphic("package/nested", "lower-third.ograf.json", "com.example.lower-third");

    caspar::ograf::manifest_registry registry(fixture.root);
    BOOST_TEST(registry.find("com.example.lower-third") != nullptr);
    BOOST_TEST(registry.find("package/nested/lower-third.ograf.json") != nullptr);
    BOOST_TEST(registry.find("package/nested/lower-third") != nullptr);
}

BOOST_AUTO_TEST_CASE(discovery_ignores_manifest_symlinks)
{
    registry_fixture fixture;
    fixture.add_graphic("package", "regular.ograf.json", "com.example.regular");
    fixture.add_graphic("linked-package", "manifest.json", "com.example.linked");
    if (!create_manifest_symlink("manifest.json", fixture.root / "linked-package" / "linked.ograf.json")) return;

    caspar::ograf::manifest_registry registry(fixture.root);
    BOOST_TEST(registry.find("com.example.regular") != nullptr);
    BOOST_TEST(registry.find("com.example.linked") == nullptr);
    BOOST_TEST(registry.find("linked-package/linked.ograf.json") == nullptr);
    BOOST_CHECK(caspar::ograf::resolve_template(registry, "linked-package/linked.ograf.json") ==
                caspar::ograf::template_kind::none);
    BOOST_TEST(registry.errors().empty());
}

BOOST_AUTO_TEST_CASE(reuses_unchanged_manifests_across_a_large_catalog)
{
    registry_fixture fixture;
    for (int i = 0; i < 100; ++i) {
        const auto id = "test-" + std::to_string(i);
        fixture.add_graphic(id, "graphic.ograf.json", id);
    }
    caspar::ograf::manifest_registry registry(fixture.root);
    const auto unchanged = registry.find("test-0");
    BOOST_REQUIRE(unchanged);
    BOOST_TEST(registry.find("test-0") == unchanged);

    fixture.add_graphic("test-1", "graphic.ograf.json", "new-id");
    BOOST_TEST(registry.find("test-1") == nullptr);
    BOOST_TEST(registry.find("new-id") != nullptr);
    BOOST_TEST(registry.find(unchanged->id) == unchanged);
}

BOOST_AUTO_TEST_CASE(reject_duplicate_manifest_ids)
{
    registry_fixture fixture;
    fixture.add_graphic("first", "first.ograf.json", "com.example.duplicate");
    fixture.add_graphic("second", "second.ograf.json", "com.example.duplicate");

    caspar::ograf::manifest_registry registry(fixture.root);

    BOOST_TEST(registry.find("com.example.duplicate") == nullptr);
    BOOST_TEST(registry.errors().size() == 2);
}

BOOST_AUTO_TEST_CASE(refresh_changed_manifest_on_lookup)
{
    registry_fixture fixture;
    fixture.add_graphic("graphic", "graphic.ograf.json", "com.example.before");

    caspar::ograf::manifest_registry registry(fixture.root);
    BOOST_TEST(registry.find("com.example.before") != nullptr);

    fixture.add_graphic("graphic", "graphic.ograf.json", "com.example.after");

    BOOST_TEST(registry.find("com.example.before") == nullptr);
    BOOST_TEST(registry.find("com.example.after") != nullptr);
}

BOOST_AUTO_TEST_CASE(prefer_html_for_extensionless_conflict)
{
    registry_fixture fixture;
    fixture.add_graphic("", "lower-third.ograf.json", "com.example.lower-third");
    registry_fixture::write(fixture.root / "lower-third.html", "<html></html>");

    caspar::ograf::manifest_registry registry(fixture.root);

    BOOST_TEST(static_cast<int>(caspar::ograf::resolve_template(registry, "lower-third")) ==
               static_cast<int>(caspar::ograf::template_kind::html));
    BOOST_TEST(static_cast<int>(caspar::ograf::resolve_template(registry, "lower-third.ograf.json")) ==
               static_cast<int>(caspar::ograf::template_kind::ograf));

    std::filesystem::remove(fixture.root / "lower-third.html");
    BOOST_TEST(static_cast<int>(caspar::ograf::resolve_template(registry, "lower-third")) ==
               static_cast<int>(caspar::ograf::template_kind::ograf));
}
