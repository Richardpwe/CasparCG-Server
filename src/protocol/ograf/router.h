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

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace caspar::ograf {
class graphics_service_interface;
class manifest_registry;
} // namespace caspar::ograf

namespace caspar::protocol::ograf {

struct api_request
{
    std::string method;
    std::string target;
    std::string body;
    std::optional<std::string> if_match;
};

struct api_response
{
    unsigned int status = 200;
    std::string  content_type{"application/json"};
    std::string  body;
    std::vector<std::pair<std::string, std::string>> headers;
};

enum class request_class { normal, stop, clear, status, catalog };

api_response make_problem_response(unsigned int       status,
                                   const std::string& detail,
                                   const std::string& instance,
                                   const std::string& type = "about:blank");

class router
{
  public:
    router(caspar::ograf::manifest_registry&          registry,
           caspar::ograf::graphics_service_interface& service,
           std::string                                base_path,
           std::string                                server_version = "unknown");

    request_class classify(const api_request& request) const;
    api_response  route(const api_request& request) const noexcept;

  private:
    caspar::ograf::manifest_registry&          registry_;
    caspar::ograf::graphics_service_interface& service_;
    std::string                                base_path_;
    std::string                                server_version_;
};

} // namespace caspar::protocol::ograf
