#include <boost/test/unit_test.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <common/os/extended_path.h>
#include <modules/ograf/runtime/package_publication_win.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

namespace {

namespace fs = std::filesystem;

struct package_directories
{
    const fs::path root = caspar::extended_file_path(
        fs::temp_directory_path() / ("casparcg-ograf-publication-" + boost::uuids::to_string(boost::uuids::random_generator()())));
    const fs::path staged = root / "staging";
    const fs::path published = root / "stable";

    package_directories()
    {
        fs::create_directories(staged);
        std::ofstream(staged / "graphic.mjs", std::ios::binary) << "complete module";
    }

    ~package_directories()
    {
        std::error_code error;
        fs::remove_all(root, error);
    }

    static auto hold_without_delete(const fs::path& path, DWORD flags)
    {
        const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, flags, nullptr);
        BOOST_REQUIRE(handle != INVALID_HANDLE_VALUE);
        return std::unique_ptr<void, decltype(&CloseHandle)>(handle, CloseHandle);
    }
};

} // namespace

BOOST_AUTO_TEST_CASE(package_publication_retries_after_the_windows_directory_handle_is_released)
{
    package_directories fixture;
    auto locked = fixture.hold_without_delete(fixture.staged / "graphic.mjs", FILE_ATTRIBUTE_NORMAL);
    int waits = 0;
    caspar::ograf::publish_package_directory(fixture.staged, fixture.published, [&](auto) {
        ++waits;
        BOOST_TEST(!fs::exists(fixture.published));
        BOOST_TEST(fs::is_regular_file(fixture.staged / "graphic.mjs"));
        locked.reset();
        return true;
    });

    BOOST_TEST(waits == 1);
    BOOST_TEST(!fs::exists(fixture.staged));
    std::ifstream input(fixture.published / "graphic.mjs", std::ios::binary);
    const std::string contents{std::istreambuf_iterator<char>(input), {}};
    BOOST_TEST(contents == "complete module");
}

BOOST_AUTO_TEST_CASE(package_publication_bounds_windows_retries_and_leaves_the_target_unpublished)
{
    package_directories fixture;
    const auto locked = fixture.hold_without_delete(fixture.staged, FILE_FLAG_BACKUP_SEMANTICS);
    int waits = 0;
    BOOST_CHECK_THROW(caspar::ograf::publish_package_directory(fixture.staged, fixture.published, [&](auto) {
        ++waits;
        return true;
    }), fs::filesystem_error);
    BOOST_TEST(waits > 0);
    BOOST_TEST(waits <= 10);
    BOOST_TEST(fs::exists(fixture.staged));
    BOOST_TEST(!fs::exists(fixture.published));
}

BOOST_AUTO_TEST_CASE(package_publication_does_not_retry_a_missing_source_directory)
{
    package_directories fixture;
    int waits = 0;
    BOOST_CHECK_THROW(caspar::ograf::publish_package_directory(fixture.root / "missing", fixture.published, [&](auto) {
        ++waits;
        return true;
    }), fs::filesystem_error);
    BOOST_TEST(waits == 0);
    BOOST_TEST(!fs::exists(fixture.published));
}
