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

#include "web_producer.h"

#include <include/cef_resource_handler.h>

namespace caspar::web {

CefRefPtr<CefResourceHandler> long_file_resource(const CefRefPtr<CefRequest>& request,
                                                 const local_file_resolver& resolve_file);

} // namespace caspar::web
