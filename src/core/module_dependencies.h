/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Helge Norberg, helge.norberg@svt.se
 */

#pragma once

#include <common/memory.h>

#include "consumer/frame_consumer_registry.h"
#include "producer/cg_proxy.h"
#include "producer/frame_producer_registry.h"

#include <functional>
#include <utility>
#include <vector>

namespace caspar::protocol::amcp {
class amcp_command_repository_wrapper;
}

namespace caspar::core {

struct module_dependencies
{
    using shutdown_callback = std::function<void()>;

    const spl::shared_ptr<cg_producer_registry>                            cg_registry;
    const spl::shared_ptr<frame_producer_registry>                         producer_registry;
    const spl::shared_ptr<frame_consumer_registry>                         consumer_registry;
    const std::shared_ptr<protocol::amcp::amcp_command_repository_wrapper> command_repository;
    const std::vector<spl::shared_ptr<video_channel>>                      channels;
    const std::function<void(shutdown_callback)>                           register_shutdown_callback;

    module_dependencies(const spl::shared_ptr<cg_producer_registry>&                            cg_registry,
                        const spl::shared_ptr<frame_producer_registry>&                         producer_registry,
                        const spl::shared_ptr<frame_consumer_registry>&                         consumer_registry,
                        const std::shared_ptr<protocol::amcp::amcp_command_repository_wrapper>& command_repository,
                        std::vector<spl::shared_ptr<video_channel>>                             channels,
                        std::function<void(shutdown_callback)>                                  register_shutdown_callback)
        : cg_registry(cg_registry)
        , producer_registry(producer_registry)
        , consumer_registry(consumer_registry)
        , command_repository(command_repository)
        , channels(std::move(channels))
        , register_shutdown_callback(std::move(register_shutdown_callback))
    {
    }
};

} // namespace caspar::core
