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

#include <common/os/windows/windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <system_error>

namespace caspar::ograf {

template <typename Pause>
void publish_package_directory(const std::filesystem::path& staged, const std::filesystem::path& published, Pause pause)
{
    using namespace std::chrono_literals;
    using clock = std::chrono::steady_clock;
    constexpr auto interval = 25ms;
    constexpr auto budget = 250ms;
    const auto deadline = clock::now() + budget;
    std::error_code error;
    for (auto retries = 0; ; ++retries) {
        std::filesystem::rename(staged, published, error);
        if (!error) return;

        const auto code = error.value();
        if (error.category() != std::system_category() ||
            (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION))
            break;
        const auto remaining = deadline - clock::now();
        if (retries == budget / interval || remaining <= clock::duration::zero() ||
            !pause(std::min(clock::duration(interval), remaining)))
            break;
    }
    throw std::filesystem::filesystem_error("rename", staged, published, error);
}

} // namespace caspar::ograf
