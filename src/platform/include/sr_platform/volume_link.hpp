#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sr::platform {

// Faithful C++20 port of mainline SonicRoute's VolumeDrag + VolumeLink (VolumeLink.cs / ProductAudio.Links.cs).
// Supports relative-delta linked playback volume scaling with anti-clamping-drift drag anchors
// and synchronized linked mute/unmute propagation.

struct LinkedEndpointState {
    std::wstring id;
    int          volume_pct = 0;   // 0..100
    bool         muted      = false;
    bool         available  = true;
};

// mute_op encoding for LinkedVolumePlanner:
//   -1 = Unchanged, 0 = Unmute, 1 = Mute, 2 = Toggle
enum class LinkedMuteOp : int8_t {
    Unchanged = -1,
    Unmute    = 0,
    Mute      = 1,
    Toggle    = 2,
};

struct LinkedWriteAction {
    std::wstring id;
    int          target_pct = -1; // -1 = unchanged, else 0..100
    LinkedMuteOp mute_op    = LinkedMuteOp::Unchanged; // Unchanged / Unmute / Mute
};

class LinkedVolumePlanner {
public:
    static bool EqualsInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            wchar_t ca = a[i];
            wchar_t cb = b[i];
            if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
            if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
            if (ca != cb) return false;
        }
        return true;
    }

    static bool ContainsId(const std::vector<std::wstring>& list, std::wstring_view id) noexcept {
        for (const auto& item : list) {
            if (EqualsInsensitive(item, id)) return true;
        }
        return false;
    }

    // Begins a fresh pointer drag gesture so peers anchor cleanly to their pre-drag levels.
    void BeginDrag() noexcept {
        ResetDrag();
        drag_armed_ = true;
    }

    // Ends the current pointer drag gesture.
    void EndDrag() noexcept {
        ResetDrag();
    }

    [[nodiscard]] bool IsDragActive() const noexcept {
        return drag_armed_ || drag_initialized_;
    }

    // Plans the source endpoint write plus all synchronized linked-peer writes (if selection.size() >= 2
    // and source_id belongs to selection). Offline/unavailable peers in selection are skipped cleanly.
    // target_source_pct: -1 if volume is not changing, otherwise 0..100.
    void PlanEndpointWrite(
        const std::vector<std::wstring>&        selection,
        std::wstring_view                       source_id,
        const std::vector<LinkedEndpointState>& endpoints,
        int                                     target_source_pct,
        LinkedMuteOp                            mute_op,
        bool                                    in_drag_gesture,
        std::vector<LinkedWriteAction>&         out_actions) {
        out_actions.clear();
        if (source_id.empty()) {
            return;
        }

        const LinkedEndpointState* src_ep = FindEndpoint(endpoints, source_id);
        const bool src_online       = (src_ep != nullptr && src_ep->available);
        const int  src_before_pct   = src_online ? std::clamp(src_ep->volume_pct, 0, 100) : 0;
        const bool src_before_muted = src_online ? src_ep->muted : false;

        const bool has_vol_write = (target_source_pct >= 0);
        const int  src_after_pct = has_vol_write ? std::clamp(target_source_pct, 0, 100) : src_before_pct;

        LinkedMuteOp resolved_mute = LinkedMuteOp::Unchanged;
        if (mute_op == LinkedMuteOp::Toggle) {
            resolved_mute = src_before_muted ? LinkedMuteOp::Unmute : LinkedMuteOp::Mute;
        } else if (mute_op == LinkedMuteOp::Mute || mute_op == LinkedMuteOp::Unmute) {
            resolved_mute = mute_op;
        }

        if (!has_vol_write && resolved_mute == LinkedMuteOp::Unchanged) {
            return;
        }

        // Source write is always emitted first.
        out_actions.push_back(LinkedWriteAction{
            src_ep ? src_ep->id : std::wstring(source_id),
            has_vol_write ? src_after_pct : -1,
            resolved_mute,
        });

        // If source_id is missing or offline (e.g., stale UI click during hotplug), do NOT fabricate
        // src_before_pct == 0 and blast online linked peers upward with a synthetic positive delta.
        if (!src_online) {
            if (!in_drag_gesture) {
                ResetDrag();
            }
            return;
        }

        // Mainline rule (ProductAudio.cs): linked propagation applies only when >= 2 outputs are linked
        // AND the controlled source belongs to the linked selection.
        if (selection.size() < 2u || !ContainsId(selection, source_id)) {
            if (!in_drag_gesture) {
                ResetDrag();
            }
            return;
        }

        int total_delta = 0;
        int step_delta  = 0;

        if (has_vol_write) {
            if (in_drag_gesture) {
                const bool same_drag = drag_initialized_
                    && EqualsInsensitive(drag_source_id_, source_id)
                    && SameSelection(drag_selection_, selection);
                if (!same_drag) {
                    drag_initialized_ = true;
                    drag_armed_       = true;
                    drag_source_id_.assign(source_id.begin(), source_id.end());
                    drag_selection_   = selection;
                    drag_source_start_ = src_before_pct;
                    drag_source_last_  = src_before_pct;
                    drag_peers_.clear();
                    for (const auto& pid : selection) {
                        if (EqualsInsensitive(pid, source_id)) continue;
                        if (const auto* pep = FindEndpoint(endpoints, pid); pep && pep->available) {
                            const int cur = std::clamp(pep->volume_pct, 0, 100);
                            drag_peers_.push_back(PeerAnchor{ pid, cur, cur });
                        }
                    }
                }
                step_delta        = src_after_pct - drag_source_last_;
                total_delta       = src_after_pct - drag_source_start_;
                drag_source_last_ = src_after_pct;
            } else {
                ResetDrag();
                step_delta  = src_after_pct - src_before_pct;
                total_delta = step_delta;
            }
        } else if (!in_drag_gesture) {
            ResetDrag();
        }

        const bool has_mute_change = (resolved_mute != LinkedMuteOp::Unchanged);
        if (step_delta == 0 && !has_mute_change) {
            return;
        }

        for (size_t idx = 0; idx < selection.size(); ++idx) {
            const auto& peer_id = selection[idx];
            if (EqualsInsensitive(peer_id, source_id)) {
                continue;
            }
            // Skip duplicate peer entries if caller passed an unsanitized selection.
            bool dup = false;
            for (size_t prev = 0; prev < idx; ++prev) {
                if (EqualsInsensitive(selection[prev], peer_id)) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            const LinkedEndpointState* pep = FindEndpoint(endpoints, peer_id);
            if (pep == nullptr || !pep->available) {
                // Dormant / unplugged linked device stays saved in config and is skipped cleanly.
                continue;
            }

            const int cur_pct = std::clamp(pep->volume_pct, 0, 100);
            int next_pct = -1;

            if (has_vol_write && step_delta != 0) {
                int anchor_start = cur_pct;
                PeerAnchor* anchor = nullptr;
                if (in_drag_gesture && drag_initialized_) {
                    anchor = FindOrJoinPeerAnchor(pep->id, cur_pct, step_delta, total_delta);
                    anchor_start = anchor->start_pct;
                }
                const int desired = std::clamp(anchor_start + total_delta, 0, 100);
                const int cmp_against = anchor ? anchor->last_pct : cur_pct;
                if (desired != cmp_against) {
                    next_pct = desired;
                    if (anchor) {
                        anchor->last_pct = desired;
                    }
                }
            }

            LinkedMuteOp peer_mute = LinkedMuteOp::Unchanged;
            if (has_mute_change) {
                const bool want_muted = (resolved_mute == LinkedMuteOp::Mute);
                if (want_muted != pep->muted) {
                    peer_mute = resolved_mute;
                }
            }

            if (next_pct >= 0 || peer_mute != LinkedMuteOp::Unchanged) {
                out_actions.push_back(LinkedWriteAction{ pep->id, next_pct, peer_mute });
            }
        }
    }

private:
    struct PeerAnchor {
        std::wstring id;
        int          start_pct = 0;
        int          last_pct  = 0;
    };

    void ResetDrag() noexcept {
        drag_armed_       = false;
        drag_initialized_ = false;
        drag_source_id_.clear();
        drag_selection_.clear();
        drag_peers_.clear();
        drag_source_start_ = 0;
        drag_source_last_  = 0;
    }

    static const LinkedEndpointState* FindEndpoint(
        const std::vector<LinkedEndpointState>& endpoints,
        std::wstring_view                       id) noexcept {
        for (const auto& ep : endpoints) {
            if (EqualsInsensitive(ep.id, id)) return &ep;
        }
        return nullptr;
    }

    static bool SameSelection(
        const std::vector<std::wstring>& a,
        const std::vector<std::wstring>& b) noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (!EqualsInsensitive(a[i], b[i])) return false;
        }
        return true;
    }

    PeerAnchor* FindOrJoinPeerAnchor(
        std::wstring_view peer_id,
        int               cur_pct,
        int               step_delta,
        int               total_delta) {
        for (auto& p : drag_peers_) {
            if (EqualsInsensitive(p.id, peer_id)) {
                return &p;
            }
        }
        // Mainline VolumeDrag.Start: a peer joining mid-drag starts from its current level offset.
        const int joined_start = cur_pct + step_delta - total_delta;
        drag_peers_.push_back(PeerAnchor{ std::wstring(peer_id), joined_start, cur_pct });
        return &drag_peers_.back();
    }

    bool                     drag_armed_        = false;
    bool                     drag_initialized_  = false;
    std::wstring             drag_source_id_;
    std::vector<std::wstring> drag_selection_;
    std::vector<PeerAnchor>  drag_peers_;
    int                      drag_source_start_ = 0;
    int                      drag_source_last_  = 0;
};

} // namespace sr::platform
