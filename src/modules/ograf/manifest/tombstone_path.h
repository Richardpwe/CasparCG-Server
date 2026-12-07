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

#include <boost/algorithm/string/predicate.hpp>

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace caspar::ograf {

inline constexpr std::string_view tombstone_marker = ".casparcg-ograf-tombstone-";
inline constexpr std::string_view tombstone_basename = "graphic.ograf.json";

inline bool is_manifest_tombstone(const std::filesystem::path& path)
{
    const auto name = path.filename().u8string();
    const std::string_view filename(reinterpret_cast<const char*>(name.data()), name.size());
    const auto marker = filename.rfind(tombstone_marker);
    if (marker == std::string_view::npos) return false;
    const auto basename = filename.substr(0, marker);
    if (!boost::algorithm::iends_with(basename, ".ograf.json")) return false;

    const auto suffix = filename.substr(marker + tombstone_marker.size());
    const auto separator = suffix.rfind('-');
    if (separator == std::string_view::npos) return false;
    const auto revision = suffix.substr(0, separator);
    const auto attempt = suffix.substr(separator + 1);
    unsigned int number = 0;
    const auto attempt_result = std::from_chars(attempt.data(), attempt.data() + attempt.size(), number);
    if (attempt_result.ec != std::errc{} || attempt_result.ptr != attempt.data() + attempt.size() ||
        number >= 100 || (attempt.size() > 1 && attempt.front() == '0')) {
        return false;
    }

    // Older releases appended the steady-clock count to the original filename.
    std::int64_t timestamp = 0;
    const auto legacy = std::from_chars(revision.data(), revision.data() + revision.size(), timestamp);
    if (legacy.ec == std::errc{} && legacy.ptr == revision.data() + revision.size())
        return std::to_string(timestamp) == revision;

    if (basename != tombstone_basename || revision.size() != 36 || revision[14] != '4' ||
        std::string_view("89ab").find(revision[19]) == std::string_view::npos) {
        return false;
    }
    for (std::size_t index = 0; index < revision.size(); ++index) {
        const char character = revision[index];
        if (index == 8 || index == 13 || index == 18 || index == 23) {
            if (character != '-') return false;
        } else if ((character < '0' || character > '9') && (character < 'a' || character > 'f')) {
            return false;
        }
    }
    return true;
}

} // namespace caspar::ograf
