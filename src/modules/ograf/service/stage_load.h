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

#include <core/producer/stage.h>

namespace caspar::ograf {

inline const char* stage_load_conflict(const core::stage_layer_snapshot& layer)
{
    const auto empty = core::frame_producer::empty();
    if (layer.foreground != empty && layer.foreground->name() != L"ograf") {
        return "The layer is playing another source. Choose a free layer or clear this layer first.";
    }
    if (layer.background != empty) {
        return "The layer has a queued source. Choose a free layer or clear this layer first.";
    }
    return nullptr;
}

} // namespace caspar::ograf
