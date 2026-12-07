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

#include "graphics_service.h"
#include "stage_load.h"

#include <modules/ograf/manifest/registry.h>
#include <modules/ograf/runtime/ograf_producer.h>

#include <web/web.h>

#include <common/env.h>
#include <common/utf.h>

#include <core/producer/stage.h>
#include <core/video_channel.h>

#include <boost/json/array.hpp>
#include <boost/log/trivial.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <unordered_set>
#include <utility>

namespace caspar::ograf {

namespace {

bool matches(const graphic_filter& filter, const located_instance& candidate)
{
    return (!filter.target || *filter.target == candidate.target) &&
           (!filter.graphic_id || *filter.graphic_id == candidate.instance.graphic->id) &&
           (!filter.graphic_instance_id || *filter.graphic_instance_id == candidate.instance.id);
}

void check_batch_shutdown()
{
    if (ograf_producer_shutting_down()) {
        throw batch_interrupted("OGraf server is shutting down. The graphic batch is incomplete.");
    }
}

template <typename ResolveProducer>
bool dispose_batch_instance(const std::string& id, const bool force, ResolveProducer resolve_producer)
{
    check_batch_shutdown();
    try {
        const auto result = resolve_producer()->dispose(id, force, check_batch_shutdown);
        if (result.status_code >= 200 && result.status_code < 300) return true;
        CASPAR_LOG(warning) << L"[ograf] GraphicInstance " << u16(id)
                            << L" rejected clear with status " << result.status_code;
    } catch (const batch_interrupted&) {
        throw;
    } catch (const std::exception& error) {
        CASPAR_LOG(warning) << L"[ograf] GraphicInstance " << u16(id)
                            << L" reported an error while being cleared; continuing the batch: " << u16(error.what());
    } catch (...) {
        CASPAR_LOG(warning) << L"[ograf] GraphicInstance " << u16(id)
                            << L" reported an unknown error while being cleared; continuing the batch";
    }
    return false;
}

} // namespace

graphics_service::graphics_service(std::vector<spl::shared_ptr<core::video_channel>> channels,
                                   manifest_registry&                                registry)
    : channels_(std::move(channels))
    , registry_(registry)
{
}

action_result graphics_service::load(const render_target      target,
                                     const std::string&       graphic_id,
                                     boost::json::value       data,
                                     const std::optional<int> cg_layer,
                                     const bool               play_on_load)
{
    if (!renderer_ready()) throw action_error(500, "OGraf renderer failed to initialize");
    auto graphic = registry_.find(graphic_id);
    if (!graphic) {
        throw action_error(404, "Could not find OGraf manifest " + graphic_id);
    }
    if (target.layer < 0) {
        throw action_error(404, "Invalid CasparCG layer " + std::to_string(target.layer));
    }

    const auto target_channel = channel(target.channel);
    const auto stage = target_channel->stage();
    const auto expected = stage->snapshot_layer(target.layer).get();
    if (const auto* conflict = stage_load_conflict(expected)) {
        throw action_error(409, "OGraf target " + std::to_string(target.channel) + "-" +
                                    std::to_string(target.layer) + ": " + conflict);
    }
    auto current = std::dynamic_pointer_cast<ograf_producer>(
        std::shared_ptr<core::frame_producer>(expected.foreground));
    const bool install = !current;
    std::optional<spl::shared_ptr<ograf_producer>> created;
    if (install) {
        created = create_ograf_producer(target_channel->frame_factory(), stage->video_format_desc());
        current = std::shared_ptr<ograf_producer>(*created);
    }

    auto result = current->load(registry_, std::move(graphic), std::move(data), cg_layer, play_on_load, [&] {
        if (install) {
            return stage->conditional_install(target.layer, *created, expected).get();
        }
        const auto actual = stage->snapshot_layer(target.layer).get();
        return actual.foreground == expected.foreground && actual.background == expected.background &&
               actual.layer_revision == expected.layer_revision && actual.stage_revision == expected.stage_revision &&
               actual.format_epoch == expected.format_epoch;
    });
    return result;
}

action_result
graphics_service::play(const render_target target, const std::string& instance_id, boost::json::object params)
{
    return require_instance(target, instance_id)->play(instance_id, std::move(params));
}

action_result
graphics_service::update(const render_target target, const std::string& instance_id, boost::json::object params)
{
    return require_instance(target, instance_id)->update(instance_id, std::move(params));
}

action_result
graphics_service::stop(const render_target target, const std::string& instance_id, boost::json::object params)
{
    return require_instance(target, instance_id)->stop(instance_id, std::move(params));
}

action_result
graphics_service::invoke_custom(const render_target target, const std::string& instance_id, boost::json::object params)
{
    return require_instance(target, instance_id)->invoke_custom(instance_id, std::move(params));
}

action_result graphics_service::dispose(const render_target target, const std::string& instance_id)
{
    try {
        auto result = require_instance(target, instance_id)->dispose(instance_id);
        cleanup_deleted_manifests();
        return result;
    } catch (...) {
        try {
            cleanup_deleted_manifests();
        } catch (...) {
        }
        throw;
    }
}

std::vector<located_instance> graphics_service::clear(const std::vector<graphic_filter>& filters)
{
    std::vector<located_instance> candidates;
    std::unordered_set<std::string> selected_ids;
    for (const auto& channel : channels_) {
        for (const auto& [layer, foreground] : channel->stage()->foregrounds().get()) {
            const auto source = std::dynamic_pointer_cast<ograf_producer>(foreground);
            if (!source) continue;
            const render_target target{channel->index(), layer};
            for (auto& instance : source->instances()) {
                located_instance location{target, std::move(instance)};
                const auto matches_location = [&](const auto& filter) { return matches(filter, location); };
                if (!filters.empty() && !std::ranges::any_of(filters, matches_location)) continue;
                if (selected_ids.insert(location.instance.id).second) candidates.push_back(std::move(location));
            }
        }
    }

    std::vector<located_instance> cleared;
    for (auto& candidate : candidates) {
        if (dispose_batch_instance(candidate.instance.id, false, [&] {
                return require_instance(candidate.target, candidate.instance.id);
            })) {
            cleared.push_back(std::move(candidate));
        }
    }
    if (!candidates.empty() && !ograf_producer_shutting_down()) cleanup_deleted_manifests();
    return cleared;
}

void graphics_service::force_delete(const std::shared_ptr<const manifest>& generation)
{
    std::vector<std::pair<std::shared_ptr<ograf_producer>, std::string>> presentations;
    for (const auto& source : live_ograf_producers()) {
        // A prepared first Play can already be visible but is not yet a loaded instance.
        for (auto& id : source->presentation_ids(generation)) {
            presentations.emplace_back(source, std::move(id));
        }
    }

    // Hide every selected revision instance before awaiting any graphic's Dispose.
    // All visibility acknowledgements share one deadline.
    const auto withdrawal_deadline = std::chrono::steady_clock::now() + withdrawal_ack_timeout;
    std::exception_ptr withdrawal_error;
    for (const auto& [source, id] : presentations) {
        try {
            source->withdraw(id, withdrawal_deadline);
        } catch (...) {
            if (!withdrawal_error) withdrawal_error = std::current_exception();
        }
    }
    if (withdrawal_error) {
        check_batch_shutdown();
        std::rethrow_exception(withdrawal_error);
    }

    for (const auto& [source, id] : presentations) {
        // A withdrawn, still-preparing instance is rolled back by Load.
        if (source->find(id)) {
            dispose_batch_instance(id, true, [&] { return source; });
        }
    }
}

std::vector<render_target> graphics_service::targets()
{
    std::vector<render_target> result;
    for (const auto& channel : channels_) {
        for (const auto& [layer, producer] : channel->stage()->foregrounds().get()) {
            if (std::dynamic_pointer_cast<ograf_producer>(producer))
                result.push_back({channel->index(), layer});
        }
    }
    return result;
}

std::vector<graphic_instance> graphics_service::instances(const render_target target)
{
    const auto current = producer(target);
    return current ? current->instances() : std::vector<graphic_instance>();
}

std::vector<located_instance> graphics_service::all_instances()
{
    std::vector<located_instance> result;
    for (const auto target : targets()) {
        for (auto& instance : instances(target)) {
            result.push_back({target, std::move(instance)});
        }
    }
    return result;
}

boost::json::object graphics_service::render_characteristics(const render_target target) const
{
    const auto         format   = channel(target.channel)->stage()->video_format_desc();
    const auto         internet = env::properties().get(L"configuration.ograf.access-to-public-internet", false);
    boost::json::array engines;
    engines.emplace_back(boost::json::object{
        {"type", "CEF"},
        {"version", web::browser_engine_version()},
    });
    return {
        {"resolution", {{"width", format.square_width}, {"height", format.square_height}}},
        {"frameRate", format.fps},
        {"accessToPublicInternet", internet},
        {"engine", std::move(engines)},
    };
}

bool graphics_service::renderer_ready() const { return web::initialized(); }

bool graphics_service::has_target(const render_target target) const
{
    return target.layer >= 0 && target.channel > 0 && static_cast<std::size_t>(target.channel) <= channels_.size();
}

void graphics_service::cleanup_deleted_manifests()
{
    for (const auto& graphic : registry_.pending_deletions()) {
        try {
            registry_.remove_unused_tombstone(graphic);
        } catch (const std::exception& error) {
            CASPAR_LOG(warning) << L"[ograf] " << u16(error.what());
        }
    }
}

spl::shared_ptr<core::video_channel> graphics_service::channel(const int index) const
{
    if (index <= 0 || static_cast<std::size_t>(index) > channels_.size()) {
        throw action_error(404, "Unknown CasparCG channel " + std::to_string(index));
    }
    return channels_[static_cast<std::size_t>(index - 1)];
}

std::shared_ptr<ograf_producer> graphics_service::producer(const render_target target)
{
    if (target.layer < 0) {
        throw action_error(404, "Invalid CasparCG layer " + std::to_string(target.layer));
    }

    const auto target_channel = channel(target.channel);
    auto       current_base   = target_channel->stage()->foreground(target.layer).get();
    return std::dynamic_pointer_cast<ograf_producer>(current_base);
}

std::shared_ptr<ograf_producer> graphics_service::require_instance(const render_target target,
                                                                   const std::string&  instance_id)
{
    auto current = producer(target);
    if (!current || !current->find(instance_id)) {
        throw action_error(404,
                           "No OGraf GraphicInstance " + instance_id + " on channel " + std::to_string(target.channel) +
                               " layer " + std::to_string(target.layer));
    }
    return current;
}

} // namespace caspar::ograf
