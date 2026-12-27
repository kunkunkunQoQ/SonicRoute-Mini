#pragma once

#include "sr_audio/types.hpp"

namespace sr::ui {

// Hit maps use row indices. A press must never survive a remapping of those
// indices to different devices, even between SyncState and the next paint.
inline bool RenderTargetsChanged(const audio::AudioSnapshot* before,
                                 const audio::AudioSnapshot* after) noexcept {
    if (before == after) return false;
    if (!before || !after || before->default_render_id != after->default_render_id ||
        before->render_endpoints.size() != after->render_endpoints.size()) return true;
    for (size_t i = 0; i < before->render_endpoints.size(); ++i) {
        const auto& a = before->render_endpoints[i];
        const auto& b = after->render_endpoints[i];
        if (a.id != b.id || a.available != b.available) return true;
    }
    return false;
}

} // namespace sr::ui
