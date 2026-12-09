// replay/frontier.cpp

#include "chronos/replay/frontier.hpp"

#include <algorithm>

namespace chronos {

void VisibilityFrontier::observe(const EventHeader& header, TimeInterval interval) {
    visible_.insert(header.id);

    if (latest_ == kNoObservation || interval.latest_ns > latest_) {
        latest_ = interval.latest_ns;
    }
    if (!have_bounds_) {
        bounds_ = interval;
        have_bounds_ = true;
    } else {
        bounds_ = bounds_.hull(interval);
    }

    if (header.source_sequence == kNoSequence) return;

    auto it = streams_.find(header.stream);
    if (it == streams_.end()) {
        StreamState state;
        state.seen = true;
        state.highest = header.source_sequence;
        // A stream captured mid-session may legitimately start anywhere, so the
        // first observed sequence defines the origin rather than a hole.
        state.contiguous = header.source_sequence;
        streams_.emplace(header.stream, state);
        return;
    }

    StreamState& state = it->second;
    state.highest = std::max(state.highest, header.source_sequence);

    if (header.source_sequence == state.contiguous + 1) {
        state.contiguous = header.source_sequence;
        // A hole does not close when later messages arrive, because the frontier
        // cannot know what those later messages depended on. It closes only if
        // the capture is re-read with the missing message present.
    } else if (header.source_sequence > state.contiguous + 1) {
        ++state.gaps;
        ++gap_count_;
    }
}

bool VisibilityFrontier::is_visible(EventId id) const noexcept {
    return visible_.find(id) != visible_.end();
}

bool VisibilityFrontier::has_gap(StreamId stream) const noexcept {
    auto it = streams_.find(stream);
    return it != streams_.end() && it->second.gaps > 0;
}

std::uint64_t VisibilityFrontier::contiguous_sequence(StreamId stream) const noexcept {
    auto it = streams_.find(stream);
    return it == streams_.end() ? 0 : it->second.contiguous;
}

void VisibilityFrontier::reset() {
    streams_.clear();
    visible_.clear();
    gap_count_ = 0;
    latest_ = kNoObservation;
    bounds_ = TimeInterval{};
    have_bounds_ = false;
}

}  // namespace chronos
