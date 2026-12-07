/*
 * Copyright (c) 2026 CasparCG contributors
 *
 * This file is part of CasparCG (www.casparcg.com).
 * It is distributed under the GNU General Public License, version 3 or later.
 */

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace caspar {

// Keep ordinary drive and UNC paths for metadata, path comparisons and URLs.
inline std::filesystem::path ordinary_file_path(std::filesystem::path path)
{
#ifdef _WIN32
    path.make_preferred();
    const std::wstring_view name = path.native();
    if (name.starts_with(LR"(\\?\)")) {
        if (name.size() >= 8 && (name[4] == L'U' || name[4] == L'u') &&
            (name[5] == L'N' || name[5] == L'n') && (name[6] == L'C' || name[6] == L'c') && name[7] == L'\\')
            return std::wstring(LR"(\\)").append(name.substr(8));
        if (name.size() >= 7 && name[5] == L':' && name[6] == L'\\')
            return std::wstring(name.substr(4));
    }
#endif
    return path;
}

// Pass an absolute, normalized, extended-length name only to native filesystem APIs.
inline std::filesystem::path extended_file_path(std::filesystem::path path)
{
#ifdef _WIN32
    path = ordinary_file_path(std::move(path));
    if (path.empty() || path.native().starts_with(LR"(\\?\)") || path.native().starts_with(LR"(\\.\)"))
        return path;
    if (!path.is_absolute()) {
        if (path.has_root_name())
            path = std::filesystem::absolute(path.root_name() / L".") / path.relative_path();
        else
            path = std::filesystem::current_path() / path;
    }
    path = path.lexically_normal();
    const auto& name = path.native();
    if (name.starts_with(LR"(\\)"))
        return std::wstring(LR"(\\?\UNC\)").append(name, 2);
    return std::wstring(LR"(\\?\)") + name;
#else
    return path;
#endif
}

} // namespace caspar
