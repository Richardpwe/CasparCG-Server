#include <boost/test/unit_test.hpp>

#include <common/os/extended_path.h>
#include <modules/ograf/manifest/registry.h>
#include <modules/ograf/manifest/schema_validator.h>
#include <modules/ograf/manifest/tombstone_path.h>

#ifdef _WIN32
#include <common/os/windows/windows.h>
#endif

#ifdef _WIN32
#include <common/os/windows/windows.h>
#endif

#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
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
    const auto                       entries = registry.list();

    BOOST_TEST(entries.size() == 1);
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
    const auto first = registry.list();
    BOOST_REQUIRE_EQUAL(first.size(), 100);
    const auto second = registry.list();
    BOOST_REQUIRE_EQUAL(second.size(), 100);
    for (std::size_t i = 0; i < first.size(); ++i)
        BOOST_TEST(first[i] == second[i]);

    fixture.add_graphic("test-1", "graphic.ograf.json", "new-id");
    BOOST_TEST(registry.find("test-1") == nullptr);
    BOOST_TEST(registry.find("new-id") != nullptr);
    BOOST_TEST(registry.find(first.front()->id) == first.front());
}

BOOST_AUTO_TEST_CASE(reject_duplicate_manifest_ids)
{
    registry_fixture fixture;
    fixture.add_graphic("first", "first.ograf.json", "com.example.duplicate");
    fixture.add_graphic("second", "second.ograf.json", "com.example.duplicate");

    caspar::ograf::manifest_registry registry(fixture.root);

    BOOST_TEST(registry.list().empty());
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

BOOST_AUTO_TEST_CASE(ignore_tombstone_files)
{
    registry_fixture fixture;
    fixture.add_graphic("graphic", "graphic.ograf.json.tombstone", "com.example.deleted");

    caspar::ograf::manifest_registry registry(fixture.root);

    BOOST_TEST(registry.list().empty());
    BOOST_TEST(registry.errors().empty());
}

BOOST_AUTO_TEST_CASE(tombstone_manifest_is_unlisted_until_last_instance_is_removed)
{
    registry_fixture fixture;
    fixture.add_graphic(long_graphic_directory(), "graphic.ograf.json", "com.example.deleted");

    caspar::ograf::manifest_registry registry(fixture.root);
    const auto                       pending = registry.tombstone_manifest("com.example.deleted");

    BOOST_REQUIRE(std::holds_alternative<caspar::ograf::manifest_tombstone>(pending));
    const auto& tombstone = std::get<caspar::ograf::manifest_tombstone>(pending);
    const auto native_tombstone = caspar::extended_file_path(tombstone.path);
    BOOST_TEST(std::filesystem::exists(native_tombstone));
    BOOST_TEST(registry.find("com.example.deleted") == nullptr);

    // A concurrent Stage move can temporarily leave a live instance out of the inventory.
    tombstone.graphic->lifetime->live_instances = 1;
    BOOST_TEST(!registry.remove_unused_tombstone(tombstone.graphic));
    BOOST_TEST(std::filesystem::exists(native_tombstone));
    tombstone.graphic->lifetime->live_instances = 0;

    BOOST_TEST(registry.remove_unused_tombstone(tombstone.graphic));
    BOOST_TEST(!std::filesystem::exists(native_tombstone));
}

BOOST_AUTO_TEST_CASE(cleanup_orphaned_tombstones_on_start)
{
    registry_fixture fixture;
    const auto directory = long_graphic_directory();
    fixture.add_graphic(directory, "graphic.ograf.json", "com.example.orphaned");
    const auto manifest  = caspar::extended_file_path(fixture.root / directory / "graphic.ograf.json");
    const auto tombstone = caspar::extended_file_path(
        fixture.root / directory / "graphic.ograf.json.casparcg-ograf-tombstone-123456789-0");
    std::filesystem::rename(manifest, tombstone);

    caspar::ograf::manifest_registry registry(fixture.root);
    BOOST_TEST(registry.cleanup_orphaned_tombstones().empty());
    BOOST_TEST(!std::filesystem::exists(tombstone));

    fixture.add_graphic(directory, "graphic.ograf.json", "com.example.orphaned");
    const auto result = registry.tombstone_manifest("com.example.orphaned", true);
    BOOST_REQUIRE(std::holds_alternative<caspar::ograf::manifest_delete_failure>(result));
    BOOST_CHECK(std::get<caspar::ograf::manifest_delete_failure>(result) ==
                caspar::ograf::manifest_delete_failure::revision_required);
}

BOOST_AUTO_TEST_CASE(orphan_cleanup_preserves_user_files_with_similar_names)
{
    using namespace caspar::ograf;
    registry_fixture fixture;
    const std::string id = "com.example.user-file";
    const auto directory = long_graphic_directory();
    const std::string names[] = {
        "graphic.ograf.json.casparcg-ograf-tombstone-1234-0.bak",
        "graphic.ograf.json.casparcg-ograf-tombstone-1234-0.ograf.json",
        "graphic.ograf.json.casparcg-ograf-tombstone-1234-100",
        "graphic.ograf.json.casparcg-ograf-tombstone-01234-1",
        "graphic.ograf.json.casparcg-ograf-tombstone-59354c0b-fb10-5280-a0cd-8b24126d86ab-0",
        "graphic.ograf.json.casparcg-ograf-tombstone-59354c0b-fb10-4280-a0cd-8b24126d86ab-0.bak",
        "other.ograf.json.casparcg-ograf-tombstone-59354c0b-fb10-4280-a0cd-8b24126d86ab-0",
    };
    const auto read = [&](const std::string& name) {
        std::ifstream input(caspar::extended_file_path(fixture.root / directory / name), std::ios::binary);
        BOOST_REQUIRE(input);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    for (const auto& name : names) fixture.add_graphic(directory, name, id);
    const auto contents = read(names[0]);
    manifest_registry registry(fixture.root);
    BOOST_TEST(registry.cleanup_orphaned_tombstones().empty());
    for (const auto& name : names) BOOST_TEST(read(name) == contents);
    const auto removed = registry.tombstone_manifest(id, true);
    BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(removed));
}

#ifdef _WIN32
BOOST_AUTO_TEST_CASE(blocked_manifest_rename_reports_the_long_unicode_path_in_utf8)
{
    using namespace caspar::ograf;
    registry_fixture fixture;
    const auto directory = long_graphic_directory();
    const std::string id = "com.example.blocked-rename";
    const std::u8string name = u8"Gr\u00FCn-\u5B57\u5E55.ograf.json";
    fixture.add_graphic(directory, "graphic.ograf.json", id);
    const auto source = caspar::extended_file_path(fixture.root / directory / std::filesystem::path(name));
    std::filesystem::rename(caspar::extended_file_path(fixture.root / directory / "graphic.ograf.json"), source);

    manifest_registry registry(fixture.root);
    const auto graphic = registry.find_package(id);
    BOOST_REQUIRE(graphic);
    {
        const auto handle = CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        BOOST_REQUIRE(handle != INVALID_HANDLE_VALUE);
        const std::unique_ptr<void, decltype(&CloseHandle)> locked(handle, CloseHandle);
        BOOST_CHECK_EXCEPTION(registry.tombstone_manifest(id, true), std::runtime_error,
                              [&](const auto& error) {
                                  const std::string_view detail(error.what());
                                  return detail.starts_with("Could not tombstone OGraf manifest ") &&
                                         detail.find(std::string(name.begin(), name.end())) != std::string_view::npos;
                              });
    }
    BOOST_TEST(std::filesystem::is_regular_file(source));
    BOOST_CHECK(registry.find(id) == graphic);
    BOOST_TEST(registry.pending_deletions().empty());
    BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(registry.tombstone_manifest(id, true)));
    BOOST_REQUIRE(registry.remove_unused_tombstone(graphic));

    fixture.add_graphic(directory, "graphic.ograf.json", id);
    const auto replacement = registry.find_package(id);
    BOOST_REQUIRE(replacement);
    const auto native_replacement = caspar::extended_file_path(replacement->manifest_path);
    {
        const auto handle = CreateFileW(native_replacement.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        BOOST_REQUIRE(handle != INVALID_HANDLE_VALUE);
        const std::unique_ptr<void, decltype(&CloseHandle)> locked(handle, CloseHandle);
        BOOST_CHECK_THROW(registry.tombstone_manifest(id, true, replacement->revision), std::runtime_error);
    }
    const auto without_revision = registry.tombstone_manifest(id, true);
    BOOST_REQUIRE(std::holds_alternative<manifest_delete_failure>(without_revision));
    BOOST_CHECK(std::get<manifest_delete_failure>(without_revision) == manifest_delete_failure::revision_required);
    BOOST_CHECK(registry.find(id) == replacement);
    BOOST_CHECK(std::holds_alternative<manifest_tombstone>(registry.tombstone_manifest(id, true, replacement->revision)));
}
#endif

BOOST_AUTO_TEST_CASE(force_delete_reserves_a_tombstone_before_recording_history)
{
    using namespace caspar::ograf;
    registry_fixture fixture;
    const std::string id = "com.example.tombstone-path-busy";
    fixture.add_graphic("graphic", "graphic.ograf.json", id);
    manifest_registry registry(fixture.root);

    const auto attempt_with_occupied_paths = [&](const std::shared_ptr<const manifest>& graphic,
                                                 const std::optional<std::string>& revision) {
        const auto parent = graphic->manifest_path.parent_path();
        const auto prefix = std::string(tombstone_basename) + std::string(tombstone_marker) + graphic->revision + "-";
        for (int attempt = 0; attempt < 100; ++attempt)
            std::filesystem::create_directory(caspar::extended_file_path(parent / (prefix + std::to_string(attempt))));

        BOOST_CHECK_EXCEPTION(registry.tombstone_manifest(id, true, revision), std::runtime_error,
                              [](const auto& error) {
                                  return std::string_view(error.what()) == "Could not allocate a unique OGraf manifest tombstone name";
                              });
        BOOST_CHECK(registry.find_package(id) == graphic);
        BOOST_TEST(registry.pending_deletions().empty());
        for (int attempt = 0; attempt < 100; ++attempt)
            std::filesystem::remove(caspar::extended_file_path(parent / (prefix + std::to_string(attempt))));
    };

    const auto first = registry.find_package(id);
    BOOST_REQUIRE(first);
    attempt_with_occupied_paths(first, std::nullopt);
    BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(registry.tombstone_manifest(id, true)));
    BOOST_REQUIRE(registry.remove_unused_tombstone(first));

    fixture.add_graphic("graphic", "graphic.ograf.json", id);
    const auto replacement = registry.find_package(id);
    BOOST_REQUIRE(replacement);
    attempt_with_occupied_paths(replacement, replacement->revision);
    const auto without_revision = registry.tombstone_manifest(id, true);
    BOOST_REQUIRE(std::holds_alternative<manifest_delete_failure>(without_revision));
    BOOST_CHECK(std::get<manifest_delete_failure>(without_revision) == manifest_delete_failure::revision_required);
}

BOOST_AUTO_TEST_CASE(force_delete_long_manifest_filename_and_cleanup_after_restart)
{
    using namespace caspar::ograf;
    registry_fixture fixture;
    const std::string id = "com.example.long-filename";
    const auto filename = std::string(234, 'x') + ".ograf.json";
    fixture.add_graphic("graphic", filename, id);

    std::filesystem::path renamed;
    std::string           old_revision;
    {
        manifest_registry registry(fixture.root);
        const auto original = registry.find(id);
        BOOST_REQUIRE(original);
        old_revision = original->revision;
        const auto removed = registry.tombstone_manifest(id, true, old_revision);
        BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(removed));
        renamed = caspar::extended_file_path(std::get<manifest_tombstone>(removed).path);
        BOOST_TEST(std::filesystem::is_regular_file(renamed));
        BOOST_TEST(!std::filesystem::exists(caspar::extended_file_path(original->manifest_path)));
        BOOST_TEST(registry.find(id) == nullptr);
    }

    fixture.add_graphic("graphic", filename, id);
    manifest_registry restarted(fixture.root);
    BOOST_REQUIRE(restarted.cleanup_orphaned_tombstones().empty());
    BOOST_TEST(!std::filesystem::exists(renamed));
    const auto replacement = restarted.find_package(id);
    BOOST_REQUIRE(replacement);
    BOOST_CHECK(std::get<manifest_delete_failure>(restarted.tombstone_manifest(id, true)) ==
                manifest_delete_failure::revision_required);
    BOOST_CHECK(std::get<manifest_delete_failure>(restarted.tombstone_manifest(id, true, old_revision)) ==
                manifest_delete_failure::revision_mismatch);
    BOOST_TEST(restarted.find(id) == replacement);
}

BOOST_AUTO_TEST_CASE(force_delete_retries_select_only_the_original_revision)
{
    using namespace caspar::ograf;
    registry_fixture fixture;
    const std::string id = "com.example.reused";
    fixture.add_graphic("graphic", "graphic.ograf.json", id);
    manifest_registry registry(fixture.root);
    const auto original = registry.find_package(id);
    BOOST_REQUIRE(original);
    const auto first = registry.tombstone_manifest(id, true, original->revision);
    BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(first));

    fixture.add_graphic("graphic", "graphic.ograf.json", id);
    const auto replacement = registry.find_package(id);
    BOOST_REQUIRE(replacement);
    BOOST_TEST(replacement->revision != original->revision);

    BOOST_CHECK(std::get<manifest_delete_failure>(registry.tombstone_manifest(id, true)) ==
                manifest_delete_failure::revision_required);
    const auto retry = [&] { return registry.tombstone_manifest(id, true, original->revision); };
    auto concurrent = std::async(std::launch::async, retry);
    BOOST_TEST(std::get<manifest_tombstone>(retry()).graphic == original);
    BOOST_TEST(std::get<manifest_tombstone>(concurrent.get()).graphic == original);
    BOOST_TEST(registry.find(id) == replacement);

    BOOST_TEST(registry.remove_unused_tombstone(original));
    BOOST_CHECK(std::get<manifest_delete_failure>(retry()) == manifest_delete_failure::revision_mismatch);
    manifest_registry restarted(fixture.root);
    BOOST_TEST(restarted.cleanup_orphaned_tombstones().empty());
    BOOST_CHECK(std::get<manifest_delete_failure>(restarted.tombstone_manifest(id, true)) ==
                manifest_delete_failure::revision_required);
    BOOST_CHECK(std::get<manifest_delete_failure>(restarted.tombstone_manifest(id, true, original->revision)) ==
                manifest_delete_failure::revision_mismatch);
    const auto after_restart = restarted.find_package(id);
    BOOST_REQUIRE(after_restart);
    BOOST_TEST(std::get<manifest_tombstone>(restarted.tombstone_manifest(id, true, after_restart->revision)).graphic ==
               after_restart);
}

BOOST_AUTO_TEST_CASE(force_delete_rejects_an_old_tag_after_an_asset_only_package_update)
{
    using namespace caspar::ograf;
    registry_fixture fixture;
    const std::string id = "com.example.asset-update";
    fixture.add_graphic("graphic", "graphic.ograf.json", id);
    const auto asset = fixture.root / "graphic" / "color.txt";
    registry_fixture::write(asset, "cyan");
    const auto timestamp = std::filesystem::last_write_time(asset);
    manifest_registry registry(fixture.root);
    const auto original = registry.find_package(id);
    BOOST_REQUIRE(original);

    registry_fixture::write(asset, "blue");
    std::filesystem::last_write_time(asset, timestamp);
    const auto deletion = registry.tombstone_manifest(id, true, original->revision);
    BOOST_REQUIRE(std::holds_alternative<manifest_delete_failure>(deletion));
    BOOST_CHECK(std::get<manifest_delete_failure>(deletion) == manifest_delete_failure::revision_mismatch);
    const auto replacement = registry.find_package(id);
    BOOST_REQUIRE(replacement);
    BOOST_TEST(replacement->revision != original->revision);
    BOOST_TEST(replacement->lifetime != original->lifetime);
    BOOST_TEST(std::filesystem::exists(replacement->manifest_path));

    const auto accepted = registry.tombstone_manifest(id, true, replacement->revision);
    BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(accepted));
    BOOST_TEST(std::get<manifest_tombstone>(accepted).graphic == replacement);
    replacement->lifetime->host_uses = 1;
    BOOST_TEST(!registry.remove_unused_tombstone(replacement));
    replacement->lifetime->host_uses = 0;
    BOOST_TEST(registry.remove_unused_tombstone(replacement));
}

BOOST_AUTO_TEST_CASE(shared_directory_manifests_have_independent_package_revisions)
{
    using namespace caspar::ograf;
    for (const std::string directory : {".", "nested"}) {
        registry_fixture fixture;
        const auto package = fixture.root / directory;
        fixture.add_graphic(directory, "a.ograf.json", "shared-a");
        fixture.add_graphic(directory, "b.ograf.json", "shared-b");
        registry_fixture::write(package / "shared.svg", "cyan");
        manifest_registry registry(fixture.root);
        const auto first = registry.find_package("shared-b");
        BOOST_REQUIRE(first);
        const auto own = registry.find_package("shared-a");
        BOOST_REQUIRE(own);

        // A changed manifest is still an independent graphic, including when its
        // spelling uses a differently cased suffix or it stops parsing.
        std::ofstream(package / "a.ograf.json", std::ios::app) << '\n';
        BOOST_TEST(registry.find_package("shared-a")->revision != own->revision);
        registry_fixture::write(package / "ignored.OGRAF.JSON", "invalid manifest");
        BOOST_TEST(registry.find_package("shared-b") == first);
        const auto tombstone = registry.tombstone_manifest("shared-a");
        BOOST_REQUIRE(std::holds_alternative<manifest_tombstone>(tombstone));
        BOOST_TEST(registry.find_package("shared-b") == first);

        const auto source = caspar::extended_file_path(std::filesystem::canonical(package));
        const auto from_load = registry.identify_package(registry.find("shared-b"), index_package(source, {}));
        BOOST_TEST(from_load == first);

        const auto timestamp = std::filesystem::last_write_time(package / "shared.svg");
        registry_fixture::write(package / "shared.svg", "blue");
        std::filesystem::last_write_time(package / "shared.svg", timestamp);
        const auto changed = registry.find_package("shared-b");
        BOOST_REQUIRE(changed);
        BOOST_TEST(changed->revision != first->revision);
        BOOST_TEST(changed->lifetime != first->lifetime);
    }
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
