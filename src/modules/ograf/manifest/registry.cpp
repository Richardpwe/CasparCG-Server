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

#include "registry.h"

#include <common/os/extended_path.h>

#include <boost/algorithm/string/predicate.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>

namespace caspar::ograf {

namespace {

std::string path_key(const std::filesystem::path& path)
{
    const auto utf8 = path.generic_u8string();
    return std::string(utf8.begin(), utf8.end());
}

bool is_manifest_path(const std::filesystem::path& path)
{
    return boost::algorithm::iends_with(path_key(path.filename()), ".ograf.json");
}

} // namespace

manifest_registry::manifest_registry(std::filesystem::path root)
    : root_(ordinary_file_path(extended_file_path(std::move(root))))
{
}

void manifest_registry::refresh()
{
    std::lock_guard lock(mutex_);

    std::unordered_map<std::string, std::shared_ptr<const manifest>>    manifests_by_path;
    std::map<std::string, std::vector<std::shared_ptr<const manifest>>> manifests_by_id;
    std::vector<registry_error>                                         scan_errors;
    std::vector<std::filesystem::path>                                  paths;

    std::error_code iterator_error;
    const auto native_root = extended_file_path(root_);
    std::filesystem::recursive_directory_iterator iterator(
        native_root, std::filesystem::directory_options::skip_permission_denied, iterator_error);
    const std::filesystem::recursive_directory_iterator end;

    while (!iterator_error && iterator != end) {
        std::error_code type_error;
        if (is_manifest_path(iterator->path()) &&
            std::filesystem::is_regular_file(iterator->symlink_status(type_error)) && !type_error) {
            paths.push_back(ordinary_file_path(iterator->path()));
        }
        iterator.increment(iterator_error);
    }
    if (iterator_error) {
        scan_errors.push_back({root_, "Could not scan OGraf manifests: " + iterator_error.message()});
    }

    std::ranges::sort(paths);
    std::erase_if(cache_, [&](const auto& entry) {
        return !std::ranges::binary_search(paths, entry.first);
    });
    for (const auto& path : paths) {
        try {
            std::ifstream input(extended_file_path(path), std::ios::binary);
            if (!input) throw manifest_error("Could not read OGraf manifest");
            const std::string contents{std::istreambuf_iterator<char>(input), {}};
            auto& [cached_contents, parsed] = cache_[path];
            if (!parsed || cached_contents != contents ||
                !std::filesystem::is_regular_file(extended_file_path(parsed->main_path))) {
                parsed = std::make_shared<const manifest>(parse_manifest(path, contents));
                cached_contents = contents;
            }
            manifests_by_id[parsed->id].push_back(parsed);
        } catch (const std::exception& error) {
            scan_errors.push_back({path, error.what()});
        }
    }

    std::unordered_map<std::string, std::shared_ptr<const manifest>> manifests_by_unique_id;
    for (const auto& [id, entries] : manifests_by_id) {
        if (entries.size() != 1) {
            for (const auto& entry : entries) {
                scan_errors.push_back({entry->manifest_path, "Duplicate OGraf manifest id: " + id});
            }
            continue;
        }

        const auto&     entry = entries.front();
        std::error_code relative_error;
        const auto relative_path =
            std::filesystem::relative(extended_file_path(entry->manifest_path), native_root, relative_error);
        if (relative_error) {
            scan_errors.push_back(
                {entry->manifest_path, "Could not make OGraf manifest path relative: " + relative_error.message()});
            continue;
        }

        manifests_by_unique_id.emplace(id, entry);
        manifests_by_path.emplace(path_key(relative_path), entry);
    }

    by_id_   = std::move(manifests_by_unique_id);
    by_path_ = std::move(manifests_by_path);
    errors_  = std::move(scan_errors);
}

std::shared_ptr<const manifest> manifest_registry::find(const std::string& id_or_path)
{
    refresh();

    std::lock_guard lock(mutex_);
    if (const auto by_id = by_id_.find(id_or_path); by_id != by_id_.end()) {
        return by_id->second;
    }

    const auto find_path = [&](const std::filesystem::path& path) -> std::shared_ptr<const manifest> {
        if (const auto found = by_path_.find(path_key(path)); found != by_path_.end()) {
            return found->second;
        }
#ifdef _WIN32
        if (path.empty() || path.has_root_path() || *path.begin() == L"..") return {};
        // Resolve Windows case variants without following links missed by discovery.
        std::error_code error;
        const auto      native_root = extended_file_path(root_);
        auto            native_path = native_root;
        for (const auto& component : path.parent_path()) {
            native_path /= component;
            if (!std::filesystem::is_directory(std::filesystem::symlink_status(native_path, error)) || error)
                return {};
        }
        native_path /= path.filename();
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(native_path, error)) || error) return {};
        const auto canonical = std::filesystem::canonical(native_path, error);
        if (error) return {};
        const auto relative = std::filesystem::relative(canonical, native_root, error);
        if (!error) {
            if (const auto found = by_path_.find(path_key(relative)); found != by_path_.end()) {
                return found->second;
            }
        }
#endif
        return {};
    };

    auto path = std::filesystem::u8path(id_or_path).lexically_normal();
    if (auto graphic = find_path(path)) return graphic;
    if (is_manifest_path(path)) return {};
    path += ".ograf.json";
    return find_path(path);
}

std::vector<registry_error> manifest_registry::errors() const
{
    std::lock_guard lock(mutex_);
    return errors_;
}

const std::filesystem::path& manifest_registry::root() const { return root_; }

template_kind resolve_template(manifest_registry& registry, const std::string& name)
{
    if (boost::algorithm::iends_with(name, ".ograf.json")) {
        return registry.find(name) != nullptr ? template_kind::ograf : template_kind::none;
    }
    if (boost::algorithm::iends_with(name, ".html")) {
        std::error_code error;
        const auto path = extended_file_path(registry.root() / std::filesystem::u8path(name));
        return std::filesystem::is_regular_file(path, error) && !error ? template_kind::html : template_kind::none;
    }

    std::error_code error;
    const auto html_path = extended_file_path(registry.root() / std::filesystem::u8path(name + ".html"));
    if (std::filesystem::is_regular_file(html_path, error) && !error) {
        return template_kind::html;
    }
    return registry.find(name) != nullptr ? template_kind::ograf : template_kind::none;
}

} // namespace caspar::ograf
