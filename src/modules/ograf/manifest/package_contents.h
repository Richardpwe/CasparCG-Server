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

#include "tombstone_path.h"

#include <common/os/extended_path.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <stdexcept>
#include <string_view>

namespace caspar::ograf {

using package_file_index = std::map<std::filesystem::path, std::uint64_t>;

inline constexpr std::uint64_t initial_content_hash = 14695981039346656037ULL;

inline std::uint64_t hash_bytes(std::uint64_t hash, const std::string_view content)
{
    for (const auto character : content) {
        hash ^= static_cast<unsigned char>(character);
        hash *= 1099511628211ULL;
    }
    return hash;
}

inline std::uint64_t hash_package_file(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not read an OGraf package asset");
    std::array<char, 64 * 1024> buffer;
    auto hash = initial_content_hash;
    do {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        hash = hash_bytes(hash, {buffer.data(), static_cast<std::size_t>(input.gcount())});
    } while (input);
    if (!input.eof() || input.bad()) throw std::runtime_error("Could not finish reading an OGraf package asset");
    return hash;
}

inline std::filesystem::path package_cache_root(const std::filesystem::path& data)
{
    return ordinary_file_path(std::filesystem::weakly_canonical(extended_file_path(data / "ograf-runtime" / "packages")));
}

inline package_file_index index_package(const std::filesystem::path& source, const std::filesystem::path& cache,
    const std::function<bool(const std::filesystem::path&)>& includes_file = {})
{
    namespace fs = std::filesystem;
    package_file_index files;
    for (auto entry = fs::recursive_directory_iterator(source); entry != fs::recursive_directory_iterator(); ++entry) {
        const auto& path = entry->path();
        if (ordinary_file_path(path) == cache || entry->is_symlink()) {
            entry.disable_recursion_pending();
            continue;
        }
        if (entry->is_regular_file() && !is_manifest_tombstone(path)) {
            const auto relative = path.lexically_relative(source);
            if (!includes_file || includes_file(relative)) files.emplace(relative, hash_package_file(path));
        }
    }
    return files;
}

} // namespace caspar::ograf
