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

#include "ograf_producer.h"

#include "action_dispatcher.h"

#include <web/producer/web_producer.h>
#include <web/web.h>

#include "ograf_host.h"
#include "../manifest/registry.h"

#include <common/env.h>
#include <common/log.h>
#include <common/os/extended_path.h>
#include <common/os/thread.h>
#include <common/utf.h>

#ifdef _WIN32
#include "package_publication_win.h"

#include <common/os/windows/windows.h>
#endif

#include <boost/json/array.hpp>
#include <boost/log/trivial.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

namespace caspar::ograf {

namespace {

using namespace std::chrono_literals;

// A transition can keep an OGraf producer alive outside the Stage foreground.
std::mutex live_producers_mutex;
std::vector<std::weak_ptr<ograf_producer>> live_producers;

class cleanup_queue
{
  public:
    cleanup_queue() : worker_([this] { run(); }) {}

    ~cleanup_queue()
    {
        {
            std::lock_guard lock(mutex_);
            draining_ = true;
        }
        changed_.notify_one();
        worker_.join();
    }

    void push(std::function<void()> task, const std::chrono::milliseconds delay)
    {
        {
            std::lock_guard lock(mutex_);
            jobs_.emplace(clock::now() + delay, std::move(task));
        }
        changed_.notify_one();
    }

  private:
    using clock = std::chrono::steady_clock;

    void run()
    {
        set_thread_name(L"OGraf cleanup");
        std::unique_lock lock(mutex_);
        for (;;) {
            if (jobs_.empty()) {
                if (draining_) return;
                changed_.wait(lock);
                continue;
            }

            const auto first = jobs_.begin();
            const auto due = first->first;
            if (!draining_ && clock::now() < due) {
                changed_.wait_until(lock, due);
                continue;
            }

            auto task = std::move(first->second);
            jobs_.erase(first);
            lock.unlock();
            try {
                task();
            } catch (...) {
                CASPAR_LOG_CURRENT_EXCEPTION();
            }
            task = {};
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::multimap<clock::time_point, std::function<void()>> jobs_;
    bool draining_ = false;
    std::thread worker_;
};

std::mutex                     cleanup_mutex;
std::unique_ptr<cleanup_queue> cleanup_worker;
std::atomic_bool               producer_shutdown{false};
bool                          cleanup_drained = false;
std::mutex                browsers_mutex;
std::vector<std::weak_ptr<web::producer>> browsers;

struct host_packages
{
    struct lease
    {
        std::shared_ptr<manifest_lifetime> lifetime;
        std::shared_ptr<const void> snapshot;

        lease(const std::shared_ptr<const manifest>& graphic, std::shared_ptr<const void> files)
            : lifetime(graphic->lifetime), snapshot(std::move(files))
        {
            ++lifetime->host_uses;
        }

        lease(const lease&) = delete;
        lease& operator=(const lease&) = delete;

        ~lease()
        {
            snapshot.reset();
            --lifetime->host_uses;
        }
    };

    std::mutex mutex;
    std::map<std::string, lease> entries;
};

bool schedule_ograf_cleanup(std::function<void()>&& task, const std::chrono::milliseconds delay)
{
    std::lock_guard lock(cleanup_mutex);
    if (cleanup_drained || (delay != 0ms && producer_shutdown.load())) return false;
    if (!cleanup_worker) cleanup_worker = std::make_unique<cleanup_queue>();
    cleanup_worker->push(std::move(task), delay);
    return true;
}

void defer_ograf_cleanup(std::function<void()> cleanup)
{
    if (!schedule_ograf_cleanup(std::move(cleanup), 0ms)) cleanup();
}

bool retryable_cleanup_error(const std::error_code& error)
{
#ifdef _WIN32
    return error.category() == std::system_category() &&
           (error.value() == ERROR_ACCESS_DENIED || error.value() == ERROR_SHARING_VIOLATION ||
            error.value() == ERROR_LOCK_VIOLATION);
#else
    return false;
#endif
}

bool is_unreserved_url_character(const unsigned char character)
{
    const bool ascii_letter = (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
    return ascii_letter || (character >= '0' && character <= '9') || character == '-' || character == '.' ||
           character == '_' || character == '~' || character == '/' || character == ':';
}

std::string file_url(const std::filesystem::path& path)
{
    const auto input = path.generic_u8string();

    static constexpr auto hex = "0123456789ABCDEF";
    std::string           encoded;
    encoded.reserve(input.size() + 16);
    for (const auto character : input) {
        const auto byte = static_cast<unsigned char>(character);
        if (is_unreserved_url_character(byte)) {
            encoded.push_back(character);
        } else {
            encoded.push_back('%');
            encoded.push_back(hex[byte >> 4]);
            encoded.push_back(hex[byte & 0x0f]);
        }
    }

#ifdef _WIN32
    return encoded.starts_with("//") ? "file:" + encoded : "file:///" + encoded;
#else
    return "file://" + encoded;
#endif
}

std::string content_hash(const std::string_view content)
{
    auto hash = hash_bytes(initial_content_hash, content);

    static constexpr auto digits = "0123456789abcdef";
    std::string           result(16, '0');
    for (auto index = result.size(); index > 0; --index) {
        result[index - 1] = digits[hash & 0x0f];
        hash >>= 4;
    }
    return result;
}

bool file_has_content(const std::filesystem::path& path, const std::string_view expected)
{
    std::ifstream input(extended_file_path(path), std::ios::binary);
    if (!input) {
        return false;
    }
    const std::string actual(std::istreambuf_iterator<char>(input), {});
    return actual == expected;
}

const std::filesystem::path& embedded_host_path()
{
    static const auto path = [] {
        const std::string_view content(
            reinterpret_cast<const char*>(host::document), sizeof(host::document) - 1);
        const auto directory = std::filesystem::weakly_canonical(extended_file_path(
            std::filesystem::absolute(std::filesystem::path(env::data_folder()) / L"ograf-runtime")));
        const auto target    = directory / u16("host-" + content_hash(content) + ".html");
        const auto native_target = extended_file_path(target);

        std::error_code error;
        std::filesystem::create_directories(extended_file_path(directory), error);
        if (error) {
            throw bridge_error("Could not create OGraf runtime directory: " + error.message());
        }

        if (!std::filesystem::exists(native_target, error)) {
            if (error) {
                throw bridge_error("Could not inspect OGraf host resource: " + error.message());
            }

            auto temporary = native_target;
            temporary += u16(".tmp-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));

            {
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                output.write(content.data(), static_cast<std::streamsize>(content.size()));
                output.close();
                if (!output) {
                    std::filesystem::remove(temporary, error);
                    throw bridge_error("Could not write embedded OGraf host resource");
                }
            }

            std::filesystem::rename(temporary, native_target, error);
            if (error) {
                std::error_code ignored;
                std::filesystem::remove(temporary, ignored);
                if (!file_has_content(target, content)) {
                    throw bridge_error("Could not publish embedded OGraf host resource: " + error.message());
                }
            }
        } else if (!file_has_content(target, content)) {
            throw bridge_error("Embedded OGraf host resource is corrupt");
        }

        return ordinary_file_path(target);
    }();
    return path;
}

std::chrono::milliseconds configured_timeout(const std::wstring& key, const int fallback)
{
    return std::chrono::milliseconds(std::max(1, env::properties().get<int>(key, fallback)));
}

boost::json::object render_characteristics(const core::video_format_desc& format_desc,
                                           const bool                     access_to_public_internet)
{
    boost::json::array engines;
    engines.emplace_back(boost::json::object{
        {"type", "CEF"},
        {"version", web::browser_engine_version()},
    });

    return {
        {"resolution", {{"width", format_desc.square_width}, {"height", format_desc.square_height}}},
        {"frameRate", format_desc.fps},
        {"accessToPublicInternet", access_to_public_internet},
        {"engine", std::move(engines)},
    };
}

} // namespace

#ifdef _WIN32
// Only serve the embedded host and already copied assets through the native
// long-file handler. Keep earlier snapshots available to live instances.
struct ograf_producer::browser_files
{
    std::mutex                      mutex;
    std::set<std::filesystem::path> paths;
};
#endif

struct ograf_producer::package_cache
{
    const std::filesystem::path path;

    ~package_cache()
    {
        std::error_code error;
        // Every live snapshot and queued retirement keeps this private cache alive.
        std::filesystem::remove_all(extended_file_path(path), error);
        if (error) {
            CASPAR_LOG(warning) << L"[ograf] Could not finish cleaning private package cache: " << path.wstring()
                                << L" (" << error.value() << L")";
        }
    }
};

struct ograf_producer::package_entry
{
    const package_file_index files;
    const std::filesystem::path path;
    std::mutex mutex;
    std::weak_ptr<const package_snapshot> active;
    std::uint64_t generation = 0;
    bool materialized = false;

    package_entry(package_file_index index, std::filesystem::path location)
        : files(std::move(index)), path(std::move(location))
    {
    }
};

struct ograf_producer::package_snapshot
{
    std::shared_ptr<package_entry> entry;
    std::shared_ptr<const package_cache> cache;
    std::uint64_t generation;
#ifdef _WIN32
    std::shared_ptr<browser_files> browser;
#endif

    ~package_snapshot()
    {
        const auto work = std::make_shared<retirement>(std::move(entry), std::move(cache), generation
#ifdef _WIN32
                                                       , std::move(browser)
#endif
        );
        defer_ograf_cleanup([work] { clean(work); });
    }

  private:
    struct retirement
    {
        const std::shared_ptr<package_entry> entry;
        const std::shared_ptr<const package_cache> cache;
        const std::uint64_t generation;
#ifdef _WIN32
        const std::shared_ptr<browser_files> browser;
#endif
        std::filesystem::path retired{};
        std::size_t next_retry = 0;

        std::error_code remove(std::filesystem::path& failed_path)
        {
            namespace fs = std::filesystem;
            std::error_code error;
            if (retired.empty()) {
                std::lock_guard lock(entry->mutex);
                // Until rename succeeds, each attempt must still own the stable address.
                if (entry->generation != generation || !entry->materialized) return {};
                auto target = cache->path / boost::uuids::to_string(boost::uuids::random_generator()());
                fs::rename(extended_file_path(entry->path), extended_file_path(target), error);
                if (error && error != std::errc::no_such_file_or_directory) {
                    // Keeping the directory intact allows an unchanged graphic to reacquire it.
                    failed_path = entry->path;
                    return error;
                }
                entry->materialized = false;
#ifdef _WIN32
                {
                    std::lock_guard browser_lock(browser->mutex);
                    for (const auto& [relative, hash] : entry->files)
                        browser->paths.erase((entry->path / relative).make_preferred());
                }
#endif
                if (error) return {};
                retired = std::move(target);
            }

            failed_path = retired;
            fs::remove_all(extended_file_path(retired), error);
            return error;
        }
    };

    static void clean(const std::shared_ptr<retirement>& work)
    {
        static constexpr std::array retry_delays{50ms, 150ms, 350ms, 700ms, 1400ms};
        std::filesystem::path failed_path;
        const auto error = work->remove(failed_path);
        if (!error) return;
        if (retryable_cleanup_error(error) && work->next_retry < retry_delays.size() &&
            schedule_ograf_cleanup([work] { clean(work); }, retry_delays[work->next_retry++])) return;

        CASPAR_LOG(warning) << L"[ograf] Could not retire package snapshot: " << failed_path.wstring()
                            << L" (" << error.value() << L")";
    }
};

ograf_producer::ograf_producer(const spl::shared_ptr<core::frame_factory>& frame_factory,
                               const core::video_format_desc&              format_desc)
    : format_desc_(format_desc)
{
    if (!web::initialized()) throw bridge_error("OGraf renderer failed to initialize");
    const auto access_to_public_internet =
        env::properties().get(L"configuration.ograf.access-to-public-internet", false);
    capabilities_ = {
        static_cast<double>(format_desc.square_width),
        static_cast<double>(format_desc.square_height),
        format_desc.fps,
        access_to_public_internet,
        {{"CEF", web::browser_engine_version()}},
    };

    auto host_files = std::make_shared<host_packages>();
    dispatcher_ = std::make_shared<action_dispatcher>([this](const std::string& request) {
        if (!web_) {
            throw bridge_error("OGraf browser bridge is closed");
        }
        web_->execute_javascript(L"window.__casparOgraphDispatch(" + u16(request) + L");");
    }, [host_files](const std::string& id) {
        std::lock_guard lock(host_files->mutex);
        host_files->entries.erase(id);
    });

    const auto action_timeout =
        configured_timeout(L"configuration.ograf.action-timeout-ms", 30000);
    const auto dispose_timeout =
        configured_timeout(L"configuration.ograf.dispose-timeout-ms", 5000);
    runtime_ = std::make_shared<graphic_runtime>(
        [dispatcher = dispatcher_](boost::json::object request, const std::chrono::milliseconds timeout) {
            return dispatcher->request(std::move(request), timeout);
        },
        action_timeout,
        dispose_timeout,
        [host_files](const std::string& id, const auto& graphic, const auto& resources) {
            std::lock_guard lock(host_files->mutex);
            host_files->entries.try_emplace(id, graphic, resources);
        });

    const auto& host_path = embedded_host_path();
    web::local_file_resolver resolve_local_file;
#ifdef _WIN32
    browser_files_ = std::make_shared<browser_files>();
    browser_files_->paths.insert(std::filesystem::path(host_path).make_preferred());
    resolve_local_file = [files = browser_files_](const std::filesystem::path& requested) {
        std::lock_guard lock(files->mutex);
        if (files->paths.contains(requested)) return requested;
        const auto matches_windows_spelling = [&](const std::filesystem::path& path) {
            return CompareStringOrdinal(path.c_str(), static_cast<int>(path.native().size()),
                                        requested.c_str(), static_cast<int>(requested.native().size()), TRUE) == CSTR_EQUAL;
        };
        // Let the filesystem resolve an approved spelling so directories
        // configured as case-sensitive retain their native behavior.
        return std::ranges::any_of(files->paths, matches_windows_spelling) ? requested : std::filesystem::path();
    };
#endif
    const auto disposed = [runtime = std::weak_ptr(runtime_)](const std::string& id, const std::string& token) {
        const auto owner = runtime.lock();
        return owner && owner->confirm_disposed(id, token);
    };
    auto rendered = web::create_producer(
        frame_factory,
        format_desc,
        u16(file_url(host_path)),
        L"ograf",
        [dispatcher = dispatcher_, disposed](const std::string& message) {
            dispatcher->handle_message(message, disposed);
        },
        access_to_public_internet,
        std::move(resolve_local_file));
    web_ = std::shared_ptr<web::producer>(rendered);
    {
        std::lock_guard lock(browsers_mutex);
        std::erase_if(browsers, [](const auto& browser) { return browser.expired(); });
        if (producer_shutdown.load()) throw batch_interrupted("OGraf renderer is shutting down");
        browsers.emplace_back(web_);
    }

}

ograf_producer::~ograf_producer()
{
    if (runtime_) {
        for (const auto& instance : runtime_->list()) {
            if (producer_shutdown.load()) break;
            try {
                runtime_->dispose(instance.id, false, [] {
                    if (producer_shutdown.load())
                        throw action_error(500, "OGraf renderer is shutting down");
                });
            } catch (const std::exception& error) {
                CASPAR_LOG(warning) << L"[ograf] Failed to dispose GraphicInstance " << u16(instance.id)
                                    << L" while closing render target: " << u16(error.what());
            }
        }
    }
    web_.reset();
    if (dispatcher_) {
        dispatcher_->cancel_all();
    }
    runtime_.reset();
}

std::pair<std::filesystem::path, std::shared_ptr<const ograf_producer::package_snapshot>>
ograf_producer::snapshot_entry(const manifest& graphic)
{
    namespace fs = std::filesystem;
    std::lock_guard lock(package_mutex_);
    const auto native_source = extended_file_path(fs::canonical(extended_file_path(graphic.manifest_path.parent_path())));
    const auto source = ordinary_file_path(native_source);
    const auto relative_main = graphic.main_path.lexically_relative(source);
    const auto cache_root = package_cache_root(env::data_folder());
    if (!package_cache_)
        package_cache_ = std::make_shared<package_cache>(
            cache_root / boost::uuids::to_string(boost::uuids::random_generator()()));

    auto index = index_package(native_source, cache_root);

    auto& candidates = packages_[source];
    const auto existing = std::ranges::find_if(candidates, [&](const auto& entry) { return entry->files == index; });
    const auto entry = existing != candidates.end() ? *existing : candidates.emplace_back(
        std::make_shared<package_entry>(std::move(index),
            package_cache_->path / boost::uuids::to_string(boost::uuids::random_generator()())));
    std::lock_guard entry_lock(entry->mutex);
    auto main = entry->path / relative_main;
    if (const auto live = entry->active.lock()) return {std::move(main), live};

    if (!entry->materialized) {
        const auto staging = package_cache_->path / boost::uuids::to_string(boost::uuids::random_generator()());
        try {
            for (const auto& [relative, expected_hash] : entry->files) {
                const auto copy = extended_file_path(staging / relative);
                fs::create_directories(copy.parent_path());
                fs::copy_file(native_source / relative, copy);
                if (hash_package_file(copy) != expected_hash)
                    throw bridge_error("OGraf package changed while staging assets");
            }
            fs::remove_all(extended_file_path(entry->path));
#ifdef _WIN32
            publish_package_directory(extended_file_path(staging), extended_file_path(entry->path), [](auto delay) {
                if (producer_shutdown.load()) return false;
                std::this_thread::sleep_for(delay);
                return !producer_shutdown.load();
            });
#else
            fs::rename(extended_file_path(staging), extended_file_path(entry->path));
#endif
        } catch (...) {
            std::error_code error;
            fs::remove_all(extended_file_path(staging), error);
            throw;
        }
#ifdef _WIN32
        {
            std::lock_guard browser_lock(browser_files_->mutex);
            for (const auto& [relative, hash] : entry->files)
                browser_files_->paths.insert((entry->path / relative).make_preferred());
        }
#endif
        entry->materialized = true;
    }
    const auto snapshot = std::make_shared<package_snapshot>(entry, package_cache_, ++entry->generation
#ifdef _WIN32
                                                              , browser_files_
#endif
    );
    entry->active = snapshot;
    return {std::move(main), snapshot};
}

action_result ograf_producer::load(manifest_registry&              registry,
                                   std::shared_ptr<const manifest> graphic,
                                   boost::json::value              data,
                                   const std::optional<int>        cg_layer,
                                   const bool                      play_on_load,
                                   std::function<bool()>           accept)
{
    if (!graphic) {
        throw action_error(404, "OGraf manifest was not found");
    }
    if (!graphic->supports(capabilities_)) {
        throw action_error(422, "OGraf renderRequirements cannot be satisfied by this render target");
    }

    const auto access_to_public_internet = capabilities_.access_to_public_internet;
    auto [entry, snapshot] = snapshot_entry(*graphic);
    graphic = registry.identify_package(graphic, snapshot->entry->files);
    if (!graphic) throw action_error(409, "OGraf package changed while staging assets");
    return runtime_->load(
        graphic,
        file_url(entry),
        std::move(data),
        render_characteristics(format_desc_, access_to_public_internet),
        cg_layer,
        play_on_load,
        std::move(accept),
        std::move(snapshot));
}

action_result ograf_producer::play(const std::string& graphic_instance_id, boost::json::object params)
{
    return runtime_->play(graphic_instance_id, std::move(params));
}

action_result ograf_producer::update(const std::string& graphic_instance_id, boost::json::object params)
{
    return runtime_->update(graphic_instance_id, std::move(params));
}

action_result ograf_producer::stop(const std::string& graphic_instance_id, boost::json::object params)
{
    return runtime_->stop(graphic_instance_id, std::move(params));
}

action_result ograf_producer::invoke_custom(const std::string& graphic_instance_id, boost::json::object params)
{
    return runtime_->invoke_custom(graphic_instance_id, std::move(params));
}

void ograf_producer::withdraw(const std::string& graphic_instance_id,
                             const std::chrono::steady_clock::time_point deadline)
{
    runtime_->withdraw(graphic_instance_id, deadline);
}

std::vector<std::string> ograf_producer::presentation_ids(const std::shared_ptr<const manifest>& generation) const
{
    return runtime_->presentation_ids(generation);
}

action_result ograf_producer::dispose(const std::string& graphic_instance_id,
                                     const bool force,
                                     const std::function<void()>& before_dispose)
{
    return runtime_->dispose(graphic_instance_id, force, before_dispose);
}

std::optional<graphic_instance> ograf_producer::find(const std::string& graphic_instance_id) const
{
    return runtime_->find(graphic_instance_id);
}

std::optional<graphic_instance> ograf_producer::find_by_cg_layer(const int cg_layer) const
{
    return runtime_->find_by_cg_layer(cg_layer);
}

std::vector<graphic_instance> ograf_producer::instances() const { return runtime_->list(); }

core::draw_frame ograf_producer::receive_impl(const core::video_field field, const int nb_samples)
{
    return web_->receive(field, nb_samples);
}

core::draw_frame ograf_producer::first_frame(const core::video_field field) { return web_->first_frame(field); }

core::draw_frame ograf_producer::last_frame(const core::video_field field) { return web_->last_frame(field); }

std::future<std::wstring> ograf_producer::call(const std::vector<std::wstring>& params)
{
    return web_->call(params);
}

core::monitor::state ograf_producer::state() const { return web_->state(); }

std::wstring ograf_producer::print() const { return L"ograf"; }

std::wstring ograf_producer::name() const { return L"ograf"; }

bool ograf_producer::is_ready() { return web_->is_ready(); }

spl::shared_ptr<ograf_producer> create_ograf_producer(
    const spl::shared_ptr<core::frame_factory>& frame_factory,
    const core::video_format_desc&              format_desc)
{
    auto producer = std::shared_ptr<ograf_producer>(
        new ograf_producer(frame_factory, format_desc), [](ograf_producer* producer) {
            defer_ograf_cleanup([producer] { delete producer; });
        });
    {
        std::lock_guard lock(live_producers_mutex);
        std::erase_if(live_producers, [](const auto& entry) { return entry.expired(); });
        live_producers.emplace_back(producer);
    }
    return spl::make_shared_ptr(std::move(producer));
}

std::vector<std::shared_ptr<ograf_producer>> live_ograf_producers()
{
    std::vector<std::shared_ptr<ograf_producer>> result;
    std::lock_guard lock(live_producers_mutex);
    std::erase_if(live_producers, [](const auto& entry) { return entry.expired(); });
    result.reserve(live_producers.size());
    for (const auto& entry : live_producers) {
        if (auto producer = entry.lock()) result.push_back(std::move(producer));
    }
    return result;
}

void begin_ograf_producer_shutdown() noexcept
{
    std::lock_guard lock(browsers_mutex);
    producer_shutdown.store(true);
    for (const auto& candidate : browsers) {
        try {
            if (const auto browser = candidate.lock()) {
                browser->execute_javascript(L"window.__casparOgraphQuiesce?.();");
            }
        } catch (const std::exception& error) {
            CASPAR_LOG(warning) << L"[ograf] Could not notify browser of shutdown: " << u16(error.what());
        }
    }
    browsers.clear();
}

bool ograf_producer_shutting_down() noexcept { return producer_shutdown.load(); }

void drain_ograf_producers()
{
    std::unique_ptr<cleanup_queue> worker;
    {
        std::lock_guard lock(cleanup_mutex);
        cleanup_drained = true;
        worker = std::move(cleanup_worker);
    }
    worker.reset();
}

} // namespace caspar::ograf
