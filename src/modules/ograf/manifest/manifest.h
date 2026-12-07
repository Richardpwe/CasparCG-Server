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

#include "package_contents.h"

#include <boost/json/object.hpp>
#include <boost/json/value.hpp>

#include <cstdint>
#include <ctime>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace caspar::ograf {

class compiled_payload_schema;

struct engine_capability
{
    std::string type;
    std::string version;
};

struct renderer_capabilities
{
    double                         width                     = 0;
    double                         height                    = 0;
    double                         frame_rate                = 0;
    bool                           access_to_public_internet = false;
    std::vector<engine_capability> engines;
};

struct custom_action
{
    std::string id;
    std::string name;
    std::shared_ptr<const compiled_payload_schema> parameter_schema;
};

struct manifest_lifetime
{
    std::mutex mutex;
    std::atomic<bool> deleted{false};
    std::atomic<unsigned> pending_loads{0};
    std::atomic<unsigned> live_instances{0};
    std::atomic<unsigned> host_uses{0};
};

struct manifest
{
    std::shared_ptr<manifest_lifetime> lifetime = std::make_shared<manifest_lifetime>();
    std::filesystem::path       manifest_path;
    std::filesystem::path       main_path;
    std::string                 id;
    std::string                 revision;
    std::shared_ptr<const package_file_index> package_files;
    std::filesystem::file_time_type manifest_write_time{};
    std::time_t catalog_modified{};
    std::string                 version;
    std::string                 name;
    std::string                 description;
    bool                        supports_real_time     = false;
    bool                        supports_non_real_time = false;
    std::int64_t                step_count             = 1;
    std::vector<custom_action>  custom_actions;
    std::shared_ptr<const compiled_payload_schema> data_schema;
    boost::json::object         raw;

    bool supports(const renderer_capabilities& capabilities) const;
};

class manifest_error : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

manifest load_manifest(const std::filesystem::path& path);
manifest parse_manifest(const std::filesystem::path& path, std::string_view contents);

} // namespace caspar::ograf
