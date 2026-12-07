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

#include "manifest.h"

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace caspar::ograf {

struct registry_error
{
    std::filesystem::path path;
    std::string           message;
};

struct manifest_tombstone
{
    std::shared_ptr<const manifest> graphic;
    std::filesystem::path path;
};

enum class manifest_delete_failure
{
    not_found,
    revision_required,
    revision_mismatch
};

using manifest_delete_result = std::variant<manifest_tombstone, manifest_delete_failure>;

enum class template_kind
{
    none,
    html,
    ograf
};

class manifest_registry
{
  public:
    explicit manifest_registry(std::filesystem::path root, std::filesystem::path package_cache = {});

    void refresh();

    std::vector<std::shared_ptr<const manifest>> list();
    std::shared_ptr<const manifest>              find(const std::string& id_or_path);
    std::shared_ptr<const manifest>              find_package(const std::string& graphic_id);
    std::shared_ptr<const manifest>              identify_package(const std::shared_ptr<const manifest>& selected,
                                                                  package_file_index files);
    std::vector<registry_error>                  errors() const;

    manifest_delete_result             tombstone_manifest(const std::string& graphic_id,
                                                          bool force = false,
                                                          const std::optional<std::string>& revision = {});
    std::vector<std::shared_ptr<const manifest>> pending_deletions() const;
    bool remove_unused_tombstone(const std::shared_ptr<const manifest>& graphic);
    std::vector<registry_error>       cleanup_orphaned_tombstones();

    const std::filesystem::path& root() const;

  private:
    void refresh_locked();

    std::filesystem::path root_;
    std::filesystem::path package_cache_;
    mutable std::mutex    mutex_;

    std::unordered_map<std::string, std::shared_ptr<const manifest>> by_id_;
    std::unordered_map<std::string, std::shared_ptr<const manifest>> by_path_;
    std::vector<registry_error>                                      errors_;
    std::vector<manifest_tombstone> tombstones_;
    std::map<std::filesystem::path, std::pair<std::string, std::shared_ptr<const manifest>>> cache_;
};

template_kind resolve_template(manifest_registry& registry, const std::string& name);

} // namespace caspar::ograf
