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

#include "long_file_resource.h"

#include <common/os/extended_path.h>

#include <include/cef_parser.h>
#include <windows.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <string_view>
#include <utility>

namespace caspar::web {

namespace {

struct byte_range
{
    int64_t first;
    int64_t last;
};

std::optional<int64_t> byte_offset(std::string_view text)
{
    int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 0) return {};
    return value;
}

std::optional<byte_range> requested_range(std::string_view header, int64_t size)
{
    if (!header.starts_with("bytes=") || header.find(',') != std::string_view::npos) return {};
    header.remove_prefix(6);
    const auto dash = header.find('-');
    if (dash == std::string_view::npos) return {};
    const auto after_dash = header.substr(dash + 1);
    if (dash == 0) {
        const auto suffix = byte_offset(after_dash);
        if (!suffix) return {};
        return byte_range{size - (std::min)(size, *suffix), size - 1};
    }

    const auto first = byte_offset(header.substr(0, dash));
    const auto last = after_dash.empty() ? std::optional<int64_t>(size - 1) : byte_offset(after_dash);
    if (!first || !last) return {};
    return byte_range{*first, (std::min)(*last, size - 1)};
}

class file_resource final : public CefResourceHandler
{
  public:
    explicit file_resource(std::filesystem::path path)
        : path_(std::move(path))
    {
    }

    ~file_resource() override
    {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }

    bool Open(CefRefPtr<CefRequest> request, bool& handle_request, CefRefPtr<CefCallback>) override
    {
        handle_request = true;
        const auto method = request->GetMethod();
        if (method != L"GET" && method != L"HEAD") {
            error_ = ERR_METHOD_NOT_SUPPORTED;
            return true;
        }
        head_only_ = method == L"HEAD";
        const auto native = extended_file_path(path_);
        file_ = CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER size{};
        if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &size)) {
            error_ = ERR_FILE_NOT_FOUND;
            return true;
        }
        size_ = size.QuadPart;
        remaining_ = size_;
        if (head_only_) return true;

        range_ = requested_range(request->GetHeaderByName("Range").ToString(), size_);
        if (range_) {
            if (range_->last < range_->first) {
                remaining_ = 0;
            } else {
                LARGE_INTEGER offset{};
                offset.QuadPart = range_->first;
                if (!SetFilePointerEx(file_, offset, nullptr, FILE_BEGIN)) error_ = ERR_FAILED;
                remaining_ = range_->last - range_->first + 1;
            }
        }
        return true;
    }

    void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override
    {
        if (error_ != ERR_NONE) {
            response->SetError(error_);
            length = 0;
            return;
        }
        auto extension = path_.extension().wstring();
        auto mime = extension.empty() ? CefString() : CefGetMimeType(extension.substr(1));
        response->SetMimeType(mime.empty() ? CefString("application/octet-stream") : mime);
        response->SetHeaderByName("Accept-Ranges", "bytes", true);
        response->SetStatus(200);
        length = head_only_ ? 0 : remaining_;
        if (head_only_) response->SetHeaderByName("Content-Length", std::to_string(size_), true);
        if (range_ && remaining_ > 0) {
            response->SetStatus(206);
            response->SetHeaderByName("Content-Range", "bytes " + std::to_string(range_->first) + "-" +
                std::to_string(range_->last) + "/" + std::to_string(size_), true);
        } else if (range_) {
            response->SetStatus(416);
            response->SetHeaderByName("Content-Range", "bytes */" + std::to_string(size_), true);
        }
    }

    bool Skip(int64_t count, int64_t& skipped, CefRefPtr<CefResourceSkipCallback>) override
    {
        // CEF asks to skip the Range start before reading the headers. Open
        // already positioned the file, including for suffix ranges.
        skipped = count;
        return true;
    }

    bool Read(void* buffer, int capacity, int& count, CefRefPtr<CefResourceReadCallback>) override
    {
        DWORD read = 0;
        const auto available = static_cast<DWORD>((std::min<int64_t>)(capacity, remaining_));
        if (available == 0) {
            count = 0;
            return false;
        }
        if (!ReadFile(file_, buffer, available, &read, nullptr) || read == 0) {
            count = ERR_FAILED;
            return false;
        }
        remaining_ -= read;
        count = static_cast<int>(read);
        return count != 0;
    }

    void Cancel() override {}

  private:
    const std::filesystem::path path_;
    HANDLE                      file_ = INVALID_HANDLE_VALUE;
    int64_t                     size_ = 0;
    int64_t                     remaining_ = 0;
    std::optional<byte_range>   range_;
    cef_errorcode_t              error_ = ERR_NONE;
    bool                        head_only_ = false;

    IMPLEMENT_REFCOUNTING(file_resource);
};

} // namespace

CefRefPtr<CefResourceHandler> long_file_resource(const CefRefPtr<CefRequest>& request,
                                                 const local_file_resolver& resolve_file)
{
    const auto url = request->GetURL();
    if (!url.ToString().starts_with("file:")) return nullptr;

    CefURLParts parts;
    if (!CefParseURL(url, parts)) return nullptr;
    constexpr auto unescape = static_cast<cef_uri_unescape_rule_t>(
        UU_NORMAL | UU_SPACES | UU_URL_SPECIAL_CHARS_EXCEPT_PATH_SEPARATORS);
    auto path = CefURIDecode(CefString(&parts.path), true, unescape).ToWString();
    if (path.empty() || path.front() != L'/') return nullptr;
    const auto host = CefString(&parts.host).ToWString();
    path = host.empty() ? path.substr(1) : L"//" + host + path;
    if (path.size() < MAX_PATH) return nullptr;

    auto local = resolve_file(std::filesystem::path(path).make_preferred());
    if (local.empty()) return nullptr;
    return new file_resource(std::move(local));
}

} // namespace caspar::web
