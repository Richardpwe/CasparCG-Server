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

#include <common/env.h>
#include <common/executor.h>
#include <common/utf.h>

#include <boost/json/array.hpp>
#include <boost/log/trivial.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string_view>
#include <thread>
#include <utility>

namespace caspar::ograf {

namespace {

std::mutex                cleanup_mutex;
std::unique_ptr<executor> cleanup_worker;
std::atomic_bool          producer_shutdown{false};
bool                      cleanup_drained = false;

void defer_ograf_cleanup(std::function<void()> cleanup)
{
    {
        std::lock_guard lock(cleanup_mutex);
        if (!cleanup_drained) {
            if (!cleanup_worker)
                cleanup_worker = std::make_unique<executor>(L"OGraf cleanup");
            cleanup_worker->begin_invoke(std::move(cleanup));
            return;
        }
    }
    cleanup();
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
    return "file:///" + encoded;
#else
    return "file://" + encoded;
#endif
}

std::string content_hash(const std::string_view content)
{
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto character : content) {
        hash ^= static_cast<unsigned char>(character);
        hash *= 1099511628211ULL;
    }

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
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return false;
    }
    const std::string actual(std::istreambuf_iterator<char>(input), {});
    return actual == expected;
}

std::wstring embedded_host_url()
{
    static const auto url = [] {
        const std::string_view content(
            reinterpret_cast<const char*>(host::document), sizeof(host::document) - 1);
        const auto directory = std::filesystem::path(env::data_folder()) / L"ograf-runtime";
        const auto target    = directory / u16("host-" + content_hash(content) + ".html");

        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            throw bridge_error("Could not create OGraf runtime directory: " + error.message());
        }

        if (!std::filesystem::exists(target, error)) {
            if (error) {
                throw bridge_error("Could not inspect OGraf host resource: " + error.message());
            }

            auto temporary = target;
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

            std::filesystem::rename(temporary, target, error);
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

        return u16(file_url(target));
    }();
    return url;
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

    dispatcher_ = std::make_shared<action_dispatcher>([this](const std::string& request) {
        if (!web_) {
            throw bridge_error("OGraf browser bridge is closed");
        }
        web_->execute_javascript(L"window.__casparOgraphDispatch(" + u16(request) + L");");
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
        dispose_timeout);

    std::weak_ptr<action_dispatcher> weak_dispatcher(dispatcher_);
    const auto disposed = [runtime = std::weak_ptr(runtime_)](const std::string& id, const std::string& token) {
        const auto owner = runtime.lock();
        return owner && owner->confirm_disposed(id, token);
    };
    auto rendered = web::create_producer(
        frame_factory,
        format_desc,
        embedded_host_url(),
        L"ograf",
        [weak_dispatcher, disposed](const std::string& message) {
            if (const auto dispatcher = weak_dispatcher.lock()) {
                dispatcher->handle_message(message, disposed);
            }
        },
        access_to_public_internet);
    web_ = std::shared_ptr<web::producer>(rendered);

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
        runtime_.reset();
    }
    web_.reset();
    if (dispatcher_) {
        dispatcher_->cancel_all();
    }
    if (!package_cache_.empty()) {
        std::error_code error;
        std::filesystem::remove_all(package_cache_, error);
        if (error) CASPAR_LOG(warning) << L"[ograf] Could not remove package snapshots: " << u16(error.message());
    }
}

std::filesystem::path ograf_producer::snapshot_entry(const manifest& graphic)
{
    namespace fs = std::filesystem;
    std::lock_guard lock(package_mutex_);
    const auto source = fs::canonical(graphic.manifest_path.parent_path());
    const auto relative_main = graphic.main_path.lexically_relative(source);
    const auto cache_root = fs::weakly_canonical(fs::path(env::data_folder()) / L"ograf-runtime" / L"packages");
    if (package_cache_.empty())
        package_cache_ = cache_root / boost::uuids::to_string(boost::uuids::random_generator()());

    package_index index;
    for (auto entry = fs::recursive_directory_iterator(source); entry != fs::recursive_directory_iterator(); ++entry) {
        const auto& path = entry->path();
        if (path == cache_root || entry->is_symlink()) {
            entry.disable_recursion_pending();
            continue;
        }
        if (!entry->is_regular_file()) continue;

        std::ifstream input(path, std::ios::binary);
        if (!input) throw bridge_error("Could not read an OGraf package asset");
        const std::string bytes{std::istreambuf_iterator<char>(input), {}};
        index.emplace(path.lexically_relative(source), content_hash(bytes));
    }

    auto& previous = packages_[source];
    if (previous.path.empty() || previous.files != index) {
        const auto destination = package_cache_ / boost::uuids::to_string(boost::uuids::random_generator()());
        try {
            for (const auto& [relative, expected_hash] : index) {
                const auto copy = destination / relative;
                fs::create_directories(copy.parent_path());
                fs::copy_file(source / relative, copy);
                std::ifstream input(copy, std::ios::binary);
                const std::string bytes{std::istreambuf_iterator<char>(input), {}};
                if (!input || content_hash(bytes) != expected_hash)
                    throw bridge_error("OGraf package changed while staging assets");
            }
        } catch (...) {
            std::error_code error;
            fs::remove_all(destination, error);
            throw;
        }
        previous = {std::move(index), destination};
    }
    return previous.path / relative_main;
}

action_result ograf_producer::load(std::shared_ptr<const manifest> graphic,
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
    return runtime_->load(
        graphic,
        file_url(snapshot_entry(*graphic)),
        std::move(data),
        render_characteristics(format_desc_, access_to_public_internet),
        cg_layer,
        play_on_load,
        std::move(accept));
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

action_result ograf_producer::dispose(const std::string& graphic_instance_id)
{
    return runtime_->dispose(graphic_instance_id);
}

std::optional<graphic_instance> ograf_producer::find_by_cg_layer(const int cg_layer) const
{
    return runtime_->find_by_cg_layer(cg_layer);
}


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
    return spl::make_shared_ptr(std::shared_ptr<ograf_producer>(
        new ograf_producer(frame_factory, format_desc), [](ograf_producer* producer) {
            defer_ograf_cleanup([producer] { delete producer; });
        }));
}

void begin_ograf_producer_shutdown() noexcept { producer_shutdown.store(true); }

bool ograf_producer_shutting_down() noexcept { return producer_shutdown.load(); }

void drain_ograf_producers()
{
    std::unique_ptr<executor> worker;
    {
        std::lock_guard lock(cleanup_mutex);
        cleanup_drained = true;
        worker = std::move(cleanup_worker);
    }
    worker.reset();
}

} // namespace caspar::ograf
