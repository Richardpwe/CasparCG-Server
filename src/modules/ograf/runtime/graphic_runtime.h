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

#pragma once

#include <modules/ograf/manifest/manifest.h>

#include <boost/json/object.hpp>
#include <boost/json/value.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace caspar::ograf {

inline constexpr auto withdrawal_ack_timeout = std::chrono::seconds(2);

struct action_result
{
    int                         status_code = 200;
    std::string                 status_message;
    boost::json::value          result;
    std::optional<std::int64_t> current_step;
    std::string                 graphic_instance_id;

    boost::json::object to_json() const;
};

class action_error : public std::runtime_error
{
  public:
    action_error(int status_code, std::string status_message);

    int status_code() const noexcept;

  private:
    int status_code_;
};

struct graphic_data_state
{
    explicit graphic_data_state(boost::json::value initial) : value(std::move(initial)) {}
    std::mutex mutex;
    boost::json::value value;
};

class batch_interrupted : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

struct graphic_instance
{
    std::string                     id;
    std::shared_ptr<const manifest> graphic;
    std::optional<int>              cg_layer;
    std::optional<std::int64_t>     current_step;
    std::shared_ptr<graphic_data_state> data;
    std::shared_ptr<const void>         resources{};
    std::uint64_t                       applied_presentation_sequence = 0;
    std::uint64_t                       presentation_generation = 0;
    bool                                withdrawn = false;
    std::string                         dispose_token{};
};

class graphic_runtime
{
  public:
    using request_handler =
        std::function<boost::json::value(boost::json::object, std::chrono::milliseconds)>;
    using retain_handler = std::function<void(const std::string&, const std::shared_ptr<const manifest>&,
                                              const std::shared_ptr<const void>&)>;

    graphic_runtime(request_handler          request,
                    std::chrono::milliseconds action_timeout,
                    std::chrono::milliseconds dispose_timeout,
                    retain_handler            retain = {});
    ~graphic_runtime();

    action_result load(std::shared_ptr<const manifest> graphic,
                       std::string                     module_url,
                       boost::json::value              data,
                       boost::json::object             render_characteristics,
                       std::optional<int>              cg_layer,
                       bool                            play_on_load,
                       std::function<bool()>           accept = {},
                       std::shared_ptr<const void>     resources = {});

    action_result play(const std::string& graphic_instance_id, boost::json::object params);
    action_result update(const std::string& graphic_instance_id, boost::json::object params);
    action_result stop(const std::string& graphic_instance_id, boost::json::object params);
    action_result invoke_custom(const std::string& graphic_instance_id, boost::json::object params);
    void          withdraw(const std::string& graphic_instance_id,
                           std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());
    action_result dispose(const std::string& graphic_instance_id, bool force = false,
                          const std::function<void()>& before_dispose = {});

    bool confirm_disposed(const std::string& graphic_instance_id, const std::string& token);

    std::optional<graphic_instance>              find(const std::string& graphic_instance_id) const;
    std::optional<graphic_instance>              find_by_cg_layer(int cg_layer) const;
    std::vector<graphic_instance>                list() const;
    std::vector<std::string> presentation_ids(const std::shared_ptr<const manifest>& generation) const;

  private:
    action_result invoke(const std::string& graphic_instance_id,
                         const std::string& operation,
                         boost::json::object params);
    action_result request_action(const std::string&        graphic_instance_id,
                                 const std::string&        operation,
                                 boost::json::object       params,
                                 std::chrono::milliseconds timeout,
                                 std::uint64_t*            host_sequence = nullptr);
    bool          discard(const std::string& graphic_instance_id) noexcept;
    void          retire_replaced(const std::string& graphic_instance_id) noexcept;
    void          remember_uncertain(const std::string& graphic_instance_id,
                                     const std::optional<std::string>& previous_instance,
                                     const std::shared_ptr<manifest_lifetime>& lifetime,
                                     const std::shared_ptr<const void>& resources);
    bool          erase_locked(const std::string& graphic_instance_id);
    void          validate_data(const manifest& graphic, const boost::json::value& data) const;
    void          validate_custom_action(const manifest& graphic, const boost::json::object& params) const;
    std::string   host_state(const std::string& graphic_instance_id);
    void          activate(const std::string& graphic_instance_id);
    void          rollback_commit(const std::string& graphic_instance_id,
                                  const std::optional<std::string>& previous_instance);
    void          reconcile_uncertain_commits(const std::function<void()>& before_step = {});

    struct uncertain_commit
    {
        std::string                 id;
        std::optional<std::string> previous_instance;
        std::shared_ptr<manifest_lifetime> lifetime;
        std::shared_ptr<const void>       resources;
    };

    struct pending_presentation
    {
        std::shared_ptr<const manifest> graphic;
        std::shared_ptr<const void>     resources;
        bool                            withdrawn = false;
    };

    request_handler request_;
    retain_handler retain_;
    std::chrono::milliseconds action_timeout_;
    std::chrono::milliseconds dispose_timeout_;

    mutable std::mutex                                mutex_;
    std::unordered_map<std::string, graphic_instance> instances_;
    std::unordered_map<std::string, pending_presentation> pending_presentations_;
    std::set<int>                                     loading_layers_;
    std::vector<uncertain_commit>                     uncertain_commits_;
    bool                                              reconciling_uncertain_commits_ = false;
};

} // namespace caspar::ograf
