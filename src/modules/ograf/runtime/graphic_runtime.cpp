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

#include "graphic_runtime.h"

#include "action_dispatcher.h"

#include <common/log.h>
#include <common/utf.h>
#include <modules/ograf/manifest/schema_validator.h>

#include <boost/json/serialize.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace caspar::ograf {

namespace {

std::string json_string(const boost::json::object& object, const boost::json::string_view key)
{
    const auto* value = object.if_contains(key);
    if (value == nullptr || !value->is_string()) {
        return {};
    }
    return {value->as_string().data(), value->as_string().size()};
}

int status_code_from(const boost::json::value& value)
{
    std::int64_t status_code = 0;
    if (value.is_int64()) {
        status_code = value.as_int64();
    } else if (value.is_uint64() &&
               value.as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        status_code = static_cast<std::int64_t>(value.as_uint64());
    } else if (value.is_double() && std::isfinite(value.as_double()) &&
               std::floor(value.as_double()) == value.as_double() &&
               value.as_double() >= static_cast<double>(std::numeric_limits<int>::min()) &&
               value.as_double() <= static_cast<double>(std::numeric_limits<int>::max())) {
        status_code = static_cast<std::int64_t>(value.as_double());
    } else {
        throw action_error(500, "OGraf ReturnPayload.statusCode must be an integer");
    }

    if (status_code < 100 || status_code > 599) {
        throw action_error(500, "OGraf ReturnPayload.statusCode must be a valid HTTP status code");
    }
    return static_cast<int>(status_code);
}

std::optional<std::int64_t> current_step_from(const boost::json::object& object)
{
    const auto* value = object.if_contains("currentStep");
    if (value == nullptr || value->is_null()) {
        return {};
    }
    if (value->is_int64()) {
        return value->as_int64();
    }
    if (value->is_uint64() &&
        value->as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return static_cast<std::int64_t>(value->as_uint64());
    }
    if (value->is_double() && std::isfinite(value->as_double()) &&
        std::floor(value->as_double()) == value->as_double() &&
        value->as_double() >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
        value->as_double() <= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
        return static_cast<std::int64_t>(value->as_double());
    }
    throw action_error(500, "OGraf ReturnPayload.currentStep must be an integer or null");
}

action_result parse_result(const boost::json::value& value, const std::string& graphic_instance_id)
{
    if (!value.is_object()) {
        throw action_error(500, "OGraf method did not return a ReturnPayload object");
    }

    const auto& object      = value.as_object();
    const auto* status_code = object.if_contains("statusCode");
    if (status_code == nullptr) {
        throw action_error(500, "OGraf ReturnPayload.statusCode is missing");
    }

    action_result result;
    result.status_code         = status_code_from(*status_code);
    result.status_message      = json_string(object, "statusMessage");
    result.result              = object.if_contains("result") != nullptr ? object.at("result") : boost::json::value();
    result.current_step        = current_step_from(object);
    result.graphic_instance_id = graphic_instance_id;

    return result;
}

bool succeeded(const action_result& result)
{
    return result.status_code >= 200 && result.status_code < 300;
}

class layer_reservation
{
  public:
    layer_reservation(std::mutex& mutex, std::set<int>& layers, const std::optional<int> layer)
        : mutex_(mutex)
        , layers_(layers)
        , layer_(layer)
    {
    }

    ~layer_reservation()
    {
        if (layer_) {
            std::lock_guard lock(mutex_);
            layers_.erase(*layer_);
        }
    }

  private:
    std::mutex&        mutex_;
    std::set<int>&     layers_;
    std::optional<int> layer_;
};

void apply_update(boost::json::value& state, const boost::json::value& patch)
{
    if (!state.is_object() || !patch.is_object()) {
        state = patch;
        return;
    }
    for (const auto& member : patch.as_object())
        apply_update(state.as_object()[member.key()], member.value());
}

} // namespace

boost::json::object action_result::to_json() const
{
    return {
        {"statusCode", status_code},
        {"statusMessage", status_message},
        {"result", result},
        {"currentStep", current_step ? boost::json::value(*current_step) : boost::json::value()},
        {"graphicInstanceId", graphic_instance_id},
    };
}

action_error::action_error(const int status_code, std::string status_message)
    : std::runtime_error(std::move(status_message))
    , status_code_(status_code)
{
}

int action_error::status_code() const noexcept { return status_code_; }

graphic_runtime::graphic_runtime(request_handler                 request,
                                 const std::chrono::milliseconds action_timeout,
                                 const std::chrono::milliseconds dispose_timeout,
                                 retain_handler                   retain)
    : request_(std::move(request))
    , retain_(std::move(retain))
    , action_timeout_(action_timeout)
    , dispose_timeout_(dispose_timeout)
{
}

graphic_runtime::~graphic_runtime()
{
    for (const auto& entry : instances_) --entry.second.graphic->lifetime->live_instances;
    for (const auto& entry : uncertain_commits_) --entry.lifetime->pending_loads;
}

action_result graphic_runtime::load(std::shared_ptr<const manifest> graphic,
                                    std::string                     module_url,
                                    boost::json::value              data,
                                    boost::json::object             render_characteristics,
                                    const std::optional<int>        cg_layer,
                                    const bool                      play_on_load,
                                    std::function<bool()>           accept,
                                    std::shared_ptr<const void>     resources)
{
    if (!graphic) {
        throw action_error(404, "OGraf manifest was not found");
    }
    const auto lifetime = graphic->lifetime;
    {
        std::lock_guard lock(lifetime->mutex);
        if (lifetime->deleted) throw action_error(409, "OGraf graphic was deleted");
        ++lifetime->pending_loads;
    }
    struct pending_load
    {
        manifest_lifetime& lifetime;
        ~pending_load() { --lifetime.pending_loads; }
    } loading{*lifetime};

    validate_data(*graphic, data);
    reconcile_uncertain_commits();

    std::optional<std::string> previous_instance;
    {
        std::lock_guard lock(mutex_);
        if (cg_layer && !loading_layers_.insert(*cg_layer).second) {
            throw action_error(409, "Another OGraf GraphicInstance is loading on this CG layer");
        }
        if (cg_layer) {
            for (const auto& [id, instance] : instances_) {
                if (instance.cg_layer == cg_layer) {
                    previous_instance = id;
                    break;
                }
            }
        }
    }
    layer_reservation reservation(mutex_, loading_layers_, cg_layer);

    const auto graphic_instance_id = boost::uuids::to_string(boost::uuids::random_generator()());
    const auto remember_unresolved = [&] { remember_uncertain(graphic_instance_id, previous_instance, lifetime, resources); };
    boost::json::object params{
        {"data", data},
        {"renderType", "realtime"},
        {"renderCharacteristics", std::move(render_characteristics)},
    };
    boost::json::object request{
        {"operation", "prepare"},
        {"graphicInstanceId", graphic_instance_id},
        {"moduleUrl", std::move(module_url)},
        {"params", std::move(params)},
    };
    if (cg_layer) {
        request["cgLayer"] = *cg_layer;
    }

    action_result result;
    if (retain_ && resources) retain_(graphic_instance_id, graphic, resources);
    try {
        result = parse_result(request_(std::move(request), action_timeout_), graphic_instance_id);
    } catch (...) {
        if (!discard(graphic_instance_id)) {
            remember_unresolved();
        }
        throw;
    }
    if (!succeeded(result)) {
        if (!discard(graphic_instance_id)) {
            remember_unresolved();
        }
        return result;
    }

    if (lifetime->deleted) {
        if (!discard(graphic_instance_id)) remember_unresolved();
        throw action_error(409, "OGraf graphic was deleted during load");
    }

    boost::json::object commit_request{
        {"operation", "commit"},
        {"graphicInstanceId", graphic_instance_id},
    };
    if (previous_instance) {
        commit_request["previousGraphicInstanceId"] = *previous_instance;
    }
    try {
        const auto committed = parse_result(request_(std::move(commit_request), action_timeout_), graphic_instance_id);
        if (!succeeded(committed)) {
            if (!discard(graphic_instance_id)) {
                remember_unresolved();
            }
            return committed;
        }
    } catch (...) {
        // A lost acknowledgement is not proof that commit failed. Query the host; never replay commit.
        std::string state;
        try {
            state = host_state(graphic_instance_id);
        } catch (...) {
            remember_unresolved();
            throw action_error(500, "OGraf commit outcome is unknown; the pending instance was not retried");
        }
        if (state != "committed") {
            if (state == "pending" || state == "absent") {
                if (state == "pending" && !discard(graphic_instance_id)) {
                    remember_unresolved();
                }
            } else {
                remember_unresolved();
            }
            throw action_error(500, "OGraf commit did not complete; host state: " + state);
        }
    }

    std::unique_lock lifetime_lock(lifetime->mutex);
    const auto rollback_candidate = [&] {
        if (lifetime_lock.owns_lock()) lifetime_lock.unlock();
        // This is a conditional host rollback of this candidate only. Never roll back the Stage:
        // its current occupant may be a newer Load, Clear, Swap, or format change.
        try {
            rollback_commit(graphic_instance_id, previous_instance);
        } catch (...) {
            remember_unresolved();
            throw action_error(500, "OGraf commit conflict could not be reconciled; instance state is unknown");
        }
        if (!discard(graphic_instance_id)) {
            remember_unresolved();
        } else {
            std::lock_guard lock(mutex_);
            pending_presentations_.erase(graphic_instance_id);
        }
    };
    try {
        if (lifetime->deleted || (accept && !accept())) {
            throw action_error(409, "OGraf render target changed during load");
        }
        if (play_on_load) {
            {
                // Force-Delete marks this lifetime under the same lock. A candidate may
                // become visible on first Play before it appears in the public inventory.
                std::lock_guard lock(mutex_);
                pending_presentations_.emplace(graphic_instance_id, pending_presentation{graphic, resources});
            }
            lifetime_lock.unlock();
            result = request_action(graphic_instance_id, "playAction", {{"delta", 1}}, action_timeout_);
            lifetime_lock.lock();
            if (lifetime->deleted) throw action_error(409, "OGraf graphic was deleted during load");
        } else if (previous_instance) {
            activate(graphic_instance_id);
        }
    } catch (...) {
        const auto failure = std::current_exception();
        rollback_candidate();
        std::rethrow_exception(failure);
    }
    if (!succeeded(result)) {
        rollback_candidate();
        return result;
    }

    {
        std::unique_lock lock(mutex_);
        const auto candidate = pending_presentations_.find(graphic_instance_id);
        if (candidate != pending_presentations_.end() && candidate->second.withdrawn) {
            lock.unlock();
            rollback_candidate();
            throw action_error(409, "OGraf GraphicInstance has been withdrawn");
        }
        instances_.emplace(graphic_instance_id,
                           graphic_instance{graphic_instance_id, std::move(graphic), cg_layer, result.current_step,
                                            std::make_shared<graphic_data_state>(std::move(data)), resources});
        // A Dispose admitted before the layer reservation can finish during the replacement.
        if (previous_instance && !erase_locked(*previous_instance)) previous_instance.reset();
        pending_presentations_.erase(graphic_instance_id);
        ++lifetime->live_instances;
    }
    lifetime_lock.unlock();

    if (previous_instance) retire_replaced(*previous_instance);
    return result;
}

action_result graphic_runtime::play(const std::string& graphic_instance_id, boost::json::object params)
{
    return invoke(graphic_instance_id, "playAction", std::move(params));
}

action_result graphic_runtime::update(const std::string& graphic_instance_id, boost::json::object params)
{
    const auto instance = find(graphic_instance_id);
    if (!instance) {
        throw action_error(404, "Unknown OGraf GraphicInstance " + graphic_instance_id);
    }
    const auto* patch = params.if_contains("data");
    if (!patch) throw action_error(400, "OGraf updateAction requires data");

    std::lock_guard lock(instance->data->mutex);
    auto next = instance->data->value;
    apply_update(next, *patch);
    validate_data(*instance->graphic, next);
    const auto result = invoke(graphic_instance_id, "updateAction", std::move(params));
    if (succeeded(result)) instance->data->value = std::move(next);
    return result;
}

action_result graphic_runtime::stop(const std::string& graphic_instance_id, boost::json::object params)
{
    return invoke(graphic_instance_id, "stopAction", std::move(params));
}

action_result graphic_runtime::invoke_custom(const std::string& graphic_instance_id, boost::json::object params)
{
    const auto instance = find(graphic_instance_id);
    if (!instance) {
        throw action_error(404, "Unknown OGraf GraphicInstance " + graphic_instance_id);
    }
    validate_custom_action(*instance->graphic, params);
    return invoke(graphic_instance_id, "customAction", std::move(params));
}

void graphic_runtime::withdraw(const std::string& graphic_instance_id,
                               const std::chrono::steady_clock::time_point deadline)
{
    std::shared_ptr<const void> resources;
    {
        std::lock_guard lock(mutex_);
        const auto found = instances_.find(graphic_instance_id);
        if (found != instances_.end()) {
            auto& instance = found->second;
            resources = instance.resources;
            if (!instance.withdrawn) {
                instance.withdrawn = true;
                ++instance.presentation_generation;
            }
        } else {
            const auto candidate = pending_presentations_.find(graphic_instance_id);
            if (candidate == pending_presentations_.end()) return;
            candidate->second.withdrawn = true;
            resources = candidate->second.resources;
        }
    }

    // The host acknowledges the visibility change without invoking graphic code.
    using clock = std::chrono::steady_clock;
    const auto now = clock::now();
    const auto final_deadline = std::min({deadline,
        now + std::chrono::duration_cast<clock::duration>(action_timeout_),
        now + std::chrono::duration_cast<clock::duration>(withdrawal_ack_timeout)});
    const auto timeout = std::max(std::chrono::milliseconds::zero(),
                                  std::chrono::duration_cast<std::chrono::milliseconds>(final_deadline - now));
    const auto result = request_action(graphic_instance_id, "withdraw", {}, timeout);
    if (!succeeded(result)) throw action_error(500, "OGraf host rejected withdrawal");
}

action_result graphic_runtime::dispose(const std::string& graphic_instance_id, const bool force,
                                       const std::function<void()>& before_dispose)
{
    if (!force) reconcile_uncertain_commits(before_dispose);
    std::shared_ptr<const void> resources;
    boost::json::object params;
    {
        std::lock_guard lock(mutex_);
        const auto found = instances_.find(graphic_instance_id);
        if (found == instances_.end()) {
            throw action_error(404, "Unknown OGraf GraphicInstance " + graphic_instance_id);
        }
        auto& instance = found->second;
        if (!force && !instance.withdrawn && instance.cg_layer && loading_layers_.contains(*instance.cg_layer)) {
            throw action_error(409, "OGraf CG layer is being replaced");
        }
        resources = instance.resources;
        // Concurrent and retried Dispose requests can share one callback in the host.
        if (instance.dispose_token.empty())
            instance.dispose_token = boost::uuids::to_string(boost::uuids::random_generator()());
        params["disposeToken"] = instance.dispose_token;
        if (force && !instance.withdrawn) {
            instance.withdrawn = true;
            ++instance.presentation_generation;
        }
    }

    if (force) params["force"] = true;
    if (before_dispose) before_dispose();
    auto result = request_action(graphic_instance_id, "dispose", std::move(params), dispose_timeout_);
    if (succeeded(result)) {
        std::lock_guard lock(mutex_);
        erase_locked(graphic_instance_id);
    }
    return result;
}

bool graphic_runtime::confirm_disposed(const std::string& graphic_instance_id, const std::string& token)
{
    std::lock_guard lock(mutex_);
    const auto instance = instances_.find(graphic_instance_id);
    if (token.empty() || instance == instances_.end() || instance->second.dispose_token != token) return false;
    return erase_locked(graphic_instance_id);
}

std::optional<graphic_instance> graphic_runtime::find(const std::string& graphic_instance_id) const
{
    std::lock_guard lock(mutex_);
    const auto      found = instances_.find(graphic_instance_id);
    return found != instances_.end() ? std::optional(found->second) : std::nullopt;
}

std::optional<graphic_instance> graphic_runtime::find_by_cg_layer(const int cg_layer) const
{
    std::lock_guard lock(mutex_);
    for (const auto& [id, instance] : instances_) {
        if (instance.cg_layer == cg_layer) {
            return instance;
        }
    }
    return {};
}

std::vector<graphic_instance> graphic_runtime::list() const
{
    std::lock_guard lock(mutex_);
    std::vector<graphic_instance> result;
    result.reserve(instances_.size());
    for (const auto& [id, instance] : instances_) {
        result.push_back(instance);
    }
    return result;
}

std::vector<std::string> graphic_runtime::presentation_ids(const std::shared_ptr<const manifest>& generation) const
{
    std::lock_guard lock(mutex_);
    std::vector<std::string> result;
    for (const auto& [id, instance] : instances_) {
        if (instance.graphic->lifetime == generation->lifetime) result.push_back(id);
    }
    for (const auto& [id, candidate] : pending_presentations_) {
        if (candidate.graphic->lifetime == generation->lifetime) result.push_back(id);
    }
    return result;
}

action_result graphic_runtime::invoke(const std::string& graphic_instance_id,
                                      const std::string& operation,
                                      boost::json::object params)
{
    reconcile_uncertain_commits();
    const bool presentation = operation == "playAction" || operation == "stopAction";
    std::uint64_t generation;
    std::shared_ptr<const void> resources;
    {
        std::lock_guard lock(mutex_);
        const auto found = instances_.find(graphic_instance_id);
        if (found == instances_.end()) {
            throw action_error(404, "Unknown OGraf GraphicInstance " + graphic_instance_id);
        }
        const auto& instance = found->second;
        if (instance.withdrawn) throw action_error(409, "OGraf GraphicInstance has been withdrawn");
        if (instance.cg_layer && loading_layers_.contains(*instance.cg_layer)) {
            throw action_error(409, "OGraf CG layer is being replaced");
        }
        generation = instance.presentation_generation;
        resources = instance.resources;
    }
    std::uint64_t sequence = 0;
    auto result = request_action(graphic_instance_id, operation, std::move(params), action_timeout_,
                                 presentation ? &sequence : nullptr);
    if (presentation && succeeded(result)) {
        std::lock_guard lock(mutex_);
        const auto      found = instances_.find(graphic_instance_id);
        if (found != instances_.end() && generation == found->second.presentation_generation &&
            sequence > found->second.applied_presentation_sequence) {
            found->second.applied_presentation_sequence = sequence;
            found->second.current_step = operation == "playAction" ? result.current_step : std::nullopt;
        }
    }
    return result;
}

action_result graphic_runtime::request_action(const std::string&        graphic_instance_id,
                                              const std::string&        operation,
                                              boost::json::object       params,
                                              const std::chrono::milliseconds timeout,
                                              std::uint64_t*              host_sequence)
{
    boost::json::object request{
        {"operation", operation},
        {"graphicInstanceId", graphic_instance_id},
        {"params", std::move(params)},
    };
    if (operation == "playAction" || operation == "stopAction") {
        const auto deadline = std::chrono::system_clock::now() + timeout;
        request["actionDeadline"] = std::chrono::duration_cast<std::chrono::milliseconds>(deadline.time_since_epoch()).count();
    }
    const auto response = request_(std::move(request), timeout);
    auto result = parse_result(response, graphic_instance_id);
    if (host_sequence && succeeded(result)) {
        const auto* sequence = response.as_object().if_contains("presentationSequence");
        boost::system::error_code error;
        *host_sequence = sequence ? sequence->to_number<std::uint64_t>(error) : 0;
        if (error || *host_sequence == 0) throw action_error(500, "Invalid OGraf host presentation sequence");
    }
    return result;
}

bool graphic_runtime::discard(const std::string& graphic_instance_id) noexcept
{
    try {
        return succeeded(request_action(graphic_instance_id, "discard", {}, dispose_timeout_));
    } catch (...) {
        return false;
    }
}

void graphic_runtime::retire_replaced(const std::string& graphic_instance_id) noexcept
{
    // Retirement acknowledgement is independent of the graphic's Dispose.
    // Replaying the same UUID once also covers an acknowledgement lost in transit.
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::min(action_timeout_,
        std::chrono::duration_cast<std::chrono::milliseconds>(withdrawal_ack_timeout));
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto remaining = deadline - clock::now();
        if (remaining <= clock::duration::zero()) break;
        const auto timeout = std::chrono::ceil<std::chrono::milliseconds>(remaining / (2 - attempt));
        try {
            if (succeeded(request_action(graphic_instance_id, "retire",
                                         {{"disposeTimeoutMs", dispose_timeout_.count()}}, timeout))) return;
        } catch (const bridge_timeout&) {
            // The host may already be retiring this UUID.
        } catch (...) {
            break;
        }
    }
    CASPAR_LOG(warning) << L"[ograf] Could not confirm retirement of GraphicInstance " << u16(graphic_instance_id);
}

void graphic_runtime::remember_uncertain(const std::string&                 graphic_instance_id,
                                         const std::optional<std::string>& previous_instance,
                                         const std::shared_ptr<manifest_lifetime>& lifetime,
                                         const std::shared_ptr<const void>& resources)
{
    std::lock_guard lock(mutex_);
    if (std::ranges::none_of(uncertain_commits_, [&](const auto& item) { return item.id == graphic_instance_id; })) {
        uncertain_commits_.push_back({graphic_instance_id, previous_instance, lifetime, resources});
        ++lifetime->pending_loads;
    }
}

std::string graphic_runtime::host_state(const std::string& graphic_instance_id)
{
    const auto response = parse_result(
        request_({{"operation", "status"}, {"graphicInstanceId", graphic_instance_id}}, action_timeout_),
        graphic_instance_id);
    if (!succeeded(response) || !response.result.is_object()) {
        throw action_error(500, "OGraf host status is unavailable");
    }
    const auto state = json_string(response.result.as_object(), "state");
    if (state.empty()) {
        throw action_error(500, "OGraf host status has no state");
    }
    return state;
}

void graphic_runtime::activate(const std::string& graphic_instance_id)
{
    try {
        const auto result = parse_result(request_(
            {{"operation", "present"}, {"graphicInstanceId", graphic_instance_id}}, action_timeout_),
            graphic_instance_id);
        if (!succeeded(result)) throw action_error(500, "OGraf host rejected presentation");
    } catch (const bridge_timeout&) {
        // Check the presentation state without replaying the graphic action.
        const auto status = parse_result(request_(
            {{"operation", "status"}, {"graphicInstanceId", graphic_instance_id}}, action_timeout_),
            graphic_instance_id);
        if (succeeded(status) && status.result.is_object()) {
            const auto& state = status.result.as_object();
            const auto* confirmed = state.if_contains("activated");
            if (json_string(state, "state") == "committed" && confirmed && confirmed->is_bool() &&
                confirmed->as_bool()) return;
        }
        throw;
    }
}

void graphic_runtime::rollback_commit(const std::string&                 graphic_instance_id,
                                      const std::optional<std::string>& previous_instance)
{
    boost::json::object request{{"operation", "rollback"}, {"graphicInstanceId", graphic_instance_id}};
    if (previous_instance) {
        request["previousGraphicInstanceId"] = *previous_instance;
    }
    const auto result = parse_result(request_(std::move(request), action_timeout_), graphic_instance_id);
    if (!succeeded(result) || !result.result.is_object() ||
        json_string(result.result.as_object(), "state") != "pending") {
        throw action_error(500, "OGraf host rejected a transactional rollback");
    }
}

void graphic_runtime::reconcile_uncertain_commits(const std::function<void()>& before_step)
{
    std::vector<uncertain_commit> pending;
    {
        std::lock_guard lock(mutex_);
        if (reconciling_uncertain_commits_) {
            throw action_error(409, "OGraf commit reconciliation is in progress");
        }
        if (uncertain_commits_.empty()) {
            return;
        }
        reconciling_uncertain_commits_ = true;
        pending = uncertain_commits_;
    }

    try {
        for (const auto& transaction : pending) {
            if (before_step) before_step();
            const auto state = host_state(transaction.id);
            if (before_step) before_step();
            if (state == "committed") {
                rollback_commit(transaction.id, transaction.previous_instance);
                if (before_step) before_step();
                if (!discard(transaction.id)) {
                    throw action_error(500, "OGraf candidate discard could not be confirmed");
                }
            } else if (state == "pending") {
                if (!discard(transaction.id)) {
                    throw action_error(500, "OGraf pending candidate discard could not be confirmed");
                }
            } else if (state != "discarding" && state != "absent") {
                throw action_error(409, "OGraf host returned an unrecognized transaction state");
            }
            std::lock_guard lock(mutex_);
            std::erase_if(uncertain_commits_, [&](const auto& item) { return item.id == transaction.id; });
            pending_presentations_.erase(transaction.id);
            --transaction.lifetime->pending_loads;
        }
    } catch (const batch_interrupted&) {
        std::lock_guard lock(mutex_);
        reconciling_uncertain_commits_ = false;
        throw;
    } catch (...) {
        std::lock_guard lock(mutex_);
        reconciling_uncertain_commits_ = false;
        throw action_error(409, "OGraf commit outcome remains unknown; no new action was sent");
    }
    std::lock_guard lock(mutex_);
    reconciling_uncertain_commits_ = false;
}

bool graphic_runtime::erase_locked(const std::string& graphic_instance_id)
{
    const auto instance = instances_.find(graphic_instance_id);
    if (instance == instances_.end()) return false;
    --instance->second.graphic->lifetime->live_instances;
    instances_.erase(instance);
    return true;
}

void graphic_runtime::validate_data(const manifest& graphic, const boost::json::value& data) const
{
    if (!graphic.data_schema) {
        return;
    }
    const auto errors = graphic.data_schema->validate(data);
    if (!errors.empty()) {
        throw action_error(400, "OGraf data does not match the manifest schema: " + errors.front());
    }
}

void graphic_runtime::validate_custom_action(const manifest& graphic, const boost::json::object& params) const
{
    const auto id = json_string(params, "id");
    if (id.empty()) {
        throw action_error(400, "OGraf customAction requires an id");
    }

    const auto action = std::ranges::find_if(graphic.custom_actions, [&](const auto& candidate) {
        return candidate.id == id;
    });
    if (action == graphic.custom_actions.end()) {
        throw action_error(404, "OGraf manifest does not declare custom action " + id);
    }

    if (!action->parameter_schema) {
        return;
    }
    const auto* payload = params.if_contains("payload");
    const auto errors = action->parameter_schema->validate(payload != nullptr ? *payload : boost::json::value());
    if (!errors.empty()) {
        throw action_error(400, "OGraf custom action payload does not match its schema: " + errors.front());
    }
}

} // namespace caspar::ograf
