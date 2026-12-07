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
#include "tombstone_path.h"

#include <common/os/extended_path.h>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/json/parse.hpp>
#include <boost/uuid/name_generator_sha1.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>

namespace caspar::ograf {

namespace {

std::filesystem::path delete_history(const std::filesystem::path& root)
{
    return root / ".casparcg-ograf-delete-history";
}

std::filesystem::path deletion_marker(const std::filesystem::path& root, const std::string& graphic_id)
{
    const boost::uuids::name_generator_sha1 make_key(boost::uuids::ns::url());
    return delete_history(root) / boost::uuids::to_string(make_key(graphic_id));
}

std::string path_key(const std::filesystem::path& path)
{
    const auto utf8 = path.generic_u8string();
    return std::string(utf8.begin(), utf8.end());
}

bool is_manifest_path(const std::filesystem::path& path)
{
    return boost::algorithm::iends_with(path_key(path.filename()), ".ograf.json");
}

bool is_revision_file(const std::filesystem::path& relative,
                      const std::filesystem::path& own_manifest,
                      const std::filesystem::path& relative_history)
{
    if (relative == own_manifest) return true;
    if (is_manifest_path(relative)) return false;
    if (relative_history.empty() || *relative_history.begin() == "..") return true;
    const auto from_history = relative.lexically_relative(relative_history);
    return from_history.empty() || *from_history.begin() == "..";
}

std::runtime_error file_operation_error(const char* operation, const std::filesystem::path& path, std::error_code error)
{
    const auto utf8 = path.u8string();
    std::string message = operation + std::string(utf8.begin(), utf8.end());
#ifdef _WIN32
    // The narrow Windows system message uses the active code page.
    message += " (error " + std::to_string(error.value()) + ")";
#else
    message += ": " + error.message();
#endif
    return std::runtime_error(message);
}

std::filesystem::path tombstone_path(const manifest& graphic)
{
    // A valid source filename may already occupy the entire filesystem component.
    const auto basename = std::string(tombstone_basename) + std::string(tombstone_marker) + graphic.revision + "-";
    for (unsigned int attempt = 0; attempt < 100; ++attempt) {
        const auto candidate = graphic.manifest_path.parent_path() / (basename + std::to_string(attempt));
        std::error_code exists_error;
        if (!std::filesystem::exists(extended_file_path(candidate), exists_error) && !exists_error) {
            return candidate;
        }
    }
    throw std::runtime_error("Could not allocate a unique OGraf manifest tombstone name");
}

} // namespace

manifest_registry::manifest_registry(std::filesystem::path root, std::filesystem::path package_cache)
    : root_(ordinary_file_path(extended_file_path(std::move(root))))
    , package_cache_(std::move(package_cache))
{
}

void manifest_registry::refresh()
{
    std::lock_guard lock(mutex_);
    refresh_locked();
}

void manifest_registry::refresh_locked()
{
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
        if (iterator->path() == delete_history(native_root)) {
            iterator.disable_recursion_pending();
        } else if (is_manifest_path(iterator->path()) &&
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
                auto graphic = parse_manifest(path, contents);
                graphic.revision = boost::uuids::to_string(boost::uuids::random_generator()());
                parsed = std::make_shared<const manifest>(std::move(graphic));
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

std::vector<std::shared_ptr<const manifest>> manifest_registry::list()
{
    refresh();

    std::lock_guard                              lock(mutex_);
    std::vector<std::shared_ptr<const manifest>> result;
    result.reserve(by_id_.size());
    for (const auto& [id, entry] : by_id_) {
        result.push_back(entry);
    }
    std::ranges::sort(result, [](const auto& left, const auto& right) { return left->id < right->id; });
    return result;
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

std::shared_ptr<const manifest> manifest_registry::find_package(const std::string& graphic_id)
{
    const auto selected = find(graphic_id);
    if (!selected || selected->id != graphic_id) return {};
    const auto source = extended_file_path(std::filesystem::canonical(
        extended_file_path(selected->manifest_path.parent_path())));
    const auto own = selected->manifest_path.filename();
    const auto history = delete_history(root_).lexically_relative(selected->manifest_path.parent_path());
    return identify_package(selected, index_package(source, package_cache_, [&](const auto& relative) {
        return is_revision_file(relative, own, history);
    }));
}

std::shared_ptr<const manifest> manifest_registry::identify_package(const std::shared_ptr<const manifest>& selected,
                                                                    package_file_index files)
{
    const auto own = selected->manifest_path.filename();
    const auto history = delete_history(root_).lexically_relative(selected->manifest_path.parent_path());
    std::erase_if(files, [&](const auto& entry) { return !is_revision_file(entry.first, own, history); });
    const auto modified = std::filesystem::last_write_time(extended_file_path(selected->manifest_path));
    const auto manifest_file = files.find(own);
    std::lock_guard lock(mutex_);
    refresh_locked();
    const auto current = by_id_.find(selected->id);
    const auto cached = cache_.find(selected->manifest_path);
    if (current == by_id_.end() || cached == cache_.end() || current->second != cached->second.second ||
        manifest_file == files.end() || manifest_file->second != hash_bytes(initial_content_hash, cached->second.first))
        return {};

    const auto& graphic = current->second;
    const bool assets_changed = graphic->package_files && *graphic->package_files != files;
    if (graphic->package_files && !assets_changed && graphic->manifest_write_time == modified)
        return graphic;
    if (graphic != selected) return {};

    auto identified = std::make_shared<manifest>(*graphic);
    identified->package_files = std::make_shared<const package_file_index>(std::move(files));
    identified->manifest_write_time = modified;
    const auto system_time = std::chrono::round<std::chrono::seconds>(
        modified - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    identified->catalog_modified = std::chrono::system_clock::to_time_t(system_time);
    if (assets_changed) {
        identified->lifetime = std::make_shared<manifest_lifetime>();
    }
    if (graphic->package_files) {
        identified->revision = boost::uuids::to_string(boost::uuids::random_generator()());
    }
    cached->second.second = identified;
    current->second = identified;
    for (auto& [path, entry] : by_path_) {
        if (entry->manifest_path == identified->manifest_path) entry = identified;
    }
    return identified;
}

manifest_delete_result manifest_registry::tombstone_manifest(const std::string& graphic_id,
                                                            const bool force,
                                                            const std::optional<std::string>& revision)
{
    if (revision) {
        std::lock_guard lock(mutex_);
        const auto pending = std::ranges::find_if(tombstones_, [&](const auto& entry) {
            return entry.graphic->id == graphic_id && entry.graphic->revision == *revision;
        });
        if (pending != tombstones_.end()) return *pending;
    }
    const auto selected = find_package(graphic_id);
    std::lock_guard lock(mutex_);
    refresh_locked();
    const auto found = by_id_.find(graphic_id);
    const auto matches_pending = [&](const auto& item) {
        return item.graphic->id == graphic_id && (!revision || item.graphic->revision == *revision);
    };
    const auto pending = std::find_if(tombstones_.rbegin(), tombstones_.rend(), matches_pending);
    if (found == by_id_.end() || (revision && found->second->revision != *revision)) {
        if (pending == tombstones_.rend()) {
            return revision ? manifest_delete_failure::revision_mismatch : manifest_delete_failure::not_found;
        }
        if (force && !revision && std::find_if(std::next(pending), tombstones_.rend(), matches_pending) !=
                                      tombstones_.rend()) {
            return manifest_delete_failure::revision_required;
        }
        return *pending;
    }

    if (selected != found->second) {
        return revision ? manifest_delete_failure::revision_mismatch : manifest_delete_failure::revision_required;
    }
    const auto marker = deletion_marker(root_, graphic_id);
    const auto native_marker = extended_file_path(marker);
    std::error_code marker_error;
    if (force && !revision) {
        if (pending != tombstones_.rend() || std::filesystem::exists(native_marker, marker_error))
            return manifest_delete_failure::revision_required;
        if (marker_error) {
            throw file_operation_error("Could not inspect OGraf manifest deletion history ", marker, marker_error);
        }
    }

    auto graphic = found->second;
    std::lock_guard lifetime_lock(graphic->lifetime->mutex);

    const auto source = graphic->manifest_path;
    const auto destination = tombstone_path(*graphic);
    // Keep this guard after the tombstone is gone so delayed, unqualified retries cannot delete a replacement.
    const bool created_marker = std::filesystem::create_directories(native_marker, marker_error);
    if (marker_error) throw file_operation_error("Could not record OGraf manifest deletion ", marker, marker_error);
    std::error_code rename_error;
    std::filesystem::rename(extended_file_path(source), extended_file_path(destination), rename_error);
    if (rename_error) {
        const auto failure = file_operation_error("Could not tombstone OGraf manifest ", source, rename_error);
        if (created_marker) {
            std::error_code rollback_error;
            std::filesystem::remove(native_marker, rollback_error);
            if (rollback_error) {
                const auto rollback = file_operation_error("Could not roll back OGraf deletion history ", marker, rollback_error);
                throw std::runtime_error(std::string(failure.what()) + ". " + rollback.what());
            }
        }
        throw failure;
    }

    by_id_.erase(found);
    std::erase_if(by_path_, [&](const auto& entry) { return entry.second->manifest_path == source; });
    cache_.erase(source);
    graphic->lifetime->deleted = true;
    tombstones_.push_back({std::move(graphic), destination});
    return tombstones_.back();
}

std::vector<std::shared_ptr<const manifest>> manifest_registry::pending_deletions() const
{
    std::lock_guard lock(mutex_);
    std::vector<std::shared_ptr<const manifest>> result;
    result.reserve(tombstones_.size());
    for (const auto& entry : tombstones_) result.push_back(entry.graphic);
    return result;
}

bool manifest_registry::remove_unused_tombstone(const std::shared_ptr<const manifest>& graphic)
{
    std::lock_guard lock(mutex_);
    const auto entry = std::ranges::find(tombstones_, graphic, &manifest_tombstone::graphic);
    if (entry == tombstones_.end()) return true;
    // No new loads can start on a tombstone. Check in-flight loads before live instances:
    // a finishing load registers its instance before releasing its pending count.
    if (graphic->lifetime->pending_loads != 0 || graphic->lifetime->live_instances != 0 ||
        graphic->lifetime->host_uses != 0) return false;

    const auto native_path = extended_file_path(entry->path);
    std::error_code remove_error;
    const auto status = std::filesystem::symlink_status(native_path, remove_error);
    if (status.type() == std::filesystem::file_type::not_found) {
        remove_error.clear();
    } else if (!remove_error) {
        if (std::filesystem::is_regular_file(status))
            std::filesystem::remove(native_path, remove_error);
        else
            remove_error = std::make_error_code(std::errc::invalid_argument);
    }
    if (remove_error) {
        throw file_operation_error("Could not remove OGraf manifest tombstone ", entry->path, remove_error);
    }
    tombstones_.erase(entry);
    return true;
}

std::vector<registry_error> manifest_registry::cleanup_orphaned_tombstones()
{
    std::lock_guard             lock(mutex_);
    std::vector<registry_error> result;
    std::error_code             iterator_error;
    const auto native_root = extended_file_path(root_);
    std::filesystem::recursive_directory_iterator iterator(
        native_root, std::filesystem::directory_options::skip_permission_denied, iterator_error);
    const std::filesystem::recursive_directory_iterator end;

    while (!iterator_error && iterator != end) {
        std::error_code type_error;
        if (iterator->path() == delete_history(native_root)) {
            iterator.disable_recursion_pending();
        } else if (is_manifest_tombstone(iterator->path()) &&
                   std::filesystem::is_regular_file(iterator->symlink_status(type_error))) {
            const auto      path = iterator->path();
            try {
                // Older servers only wrote the tombstone. Record its ID before discarding it.
                std::ifstream input(path, std::ios::binary);
                if (!input) throw manifest_error("Could not read OGraf manifest tombstone");
                const std::string contents{std::istreambuf_iterator<char>(input), {}};
                const auto        graphic_id = boost::json::parse(contents).as_object().at("id").as_string();
                std::filesystem::create_directories(deletion_marker(native_root, std::string(graphic_id)));
                input.close();
                std::filesystem::remove(path);
            } catch (const std::exception& error) {
                result.push_back(
                    {ordinary_file_path(path), "Could not remove orphaned OGraf tombstone: " + std::string(error.what())});
            }
        }
        iterator.increment(iterator_error);
    }
    if (iterator_error) {
        result.push_back({root_, "Could not scan orphaned OGraf tombstones: " + iterator_error.message()});
    }
    return result;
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
