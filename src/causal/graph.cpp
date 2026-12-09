// causal/graph.cpp -- reachability, cycle detection and deterministic order.

#include "chronos/causal/graph.hpp"

#include <algorithm>
#include <queue>
#include <tuple>

namespace chronos {

void CausalGraph::add_node(EventId id, TimeInterval interval) {
    auto it = id_to_index_.find(id);
    if (it != id_to_index_.end()) {
        nodes_[it->second].interval = interval;
        return;
    }
    id_to_index_.emplace(id, static_cast<std::uint32_t>(nodes_.size()));
    Node node;
    node.id = id;
    node.interval = interval;
    nodes_.push_back(std::move(node));
}

std::uint32_t CausalGraph::index_of(EventId id) const noexcept {
    auto it = id_to_index_.find(id);
    return it == id_to_index_.end() ? static_cast<std::uint32_t>(-1) : it->second;
}

bool CausalGraph::contains(EventId id) const noexcept {
    return id_to_index_.find(id) != id_to_index_.end();
}

Status CausalGraph::add_edge(EventId parent, EventId child) {
    const std::uint32_t p = index_of(parent);
    const std::uint32_t c = index_of(child);
    if (p == static_cast<std::uint32_t>(-1) || c == static_cast<std::uint32_t>(-1)) {
        // An edge to a missing node would silently weaken a proof, so it is an
        // error rather than a no-op.
        return Status::not_found;
    }
    if (p == c) return Status::cycle_detected;

    auto& children = nodes_[p].children;
    if (std::find(children.begin(), children.end(), c) != children.end()) {
        return Status::ok;  // idempotent: duplicated evidence is still one edge
    }
    children.push_back(c);
    nodes_[c].parents.push_back(p);
    ++edge_count_;
    return Status::ok;
}

Status CausalGraph::add_edge_checked(EventId parent, EventId child) {
    const std::uint32_t p = index_of(parent);
    const std::uint32_t c = index_of(child);
    if (p == static_cast<std::uint32_t>(-1) || c == static_cast<std::uint32_t>(-1)) {
        return Status::not_found;
    }
    // Adding p->c closes a cycle iff c already reaches p.
    if (p == c || reachable(c, p)) return Status::cycle_detected;
    return add_edge(parent, child);
}

bool CausalGraph::reachable(std::uint32_t from, std::uint32_t to) const {
    if (from == to) return true;
    std::vector<std::uint8_t> seen(nodes_.size(), 0);
    std::vector<std::uint32_t> stack{from};
    seen[from] = 1;
    while (!stack.empty()) {
        const std::uint32_t current = stack.back();
        stack.pop_back();
        for (const std::uint32_t child : nodes_[current].children) {
            if (child == to) return true;
            if (seen[child] == 0) {
                seen[child] = 1;
                stack.push_back(child);
            }
        }
    }
    return false;
}

CausalRelation CausalGraph::relation(EventId a, EventId b) const {
    if (a == b) return contains(a) ? CausalRelation::same : CausalRelation::unknown;
    const std::uint32_t ia = index_of(a);
    const std::uint32_t ib = index_of(b);
    if (ia == static_cast<std::uint32_t>(-1) || ib == static_cast<std::uint32_t>(-1)) {
        return CausalRelation::unknown;
    }
    if (reachable(ia, ib)) return CausalRelation::before;
    if (reachable(ib, ia)) return CausalRelation::after;
    return CausalRelation::concurrent;
}

Status CausalGraph::find_cycle(std::vector<EventId>& cycle) const {
    cycle.clear();
    // Iterative three-colour DFS: recursive DFS overflows the stack on chains of
    // hundreds of thousands of events, which real captures contain.
    enum Colour : std::uint8_t { white = 0, grey = 1, black = 2 };
    std::vector<std::uint8_t> colour(nodes_.size(), white);
    struct Frame {
        std::uint32_t node;
        std::size_t next_child;
    };
    std::vector<Frame> frames;
    std::vector<std::uint32_t> path;

    for (std::uint32_t start = 0; start < nodes_.size(); ++start) {
        if (colour[start] != white) continue;
        frames.push_back(Frame{start, 0});
        colour[start] = grey;
        path.push_back(start);

        while (!frames.empty()) {
            Frame& frame = frames.back();
            const Node& node = nodes_[frame.node];
            if (frame.next_child < node.children.size()) {
                const std::uint32_t child = node.children[frame.next_child];
                ++frame.next_child;
                if (colour[child] == white) {
                    colour[child] = grey;
                    path.push_back(child);
                    frames.push_back(Frame{child, 0});
                } else if (colour[child] == grey) {
                    // Report ids, not internal indices: the caller prints them.
                    const auto first = std::find(path.begin(), path.end(), child);
                    cycle.clear();
                    for (auto it = first; it != path.end(); ++it) {
                        cycle.push_back(nodes_[*it].id);
                    }
                    cycle.push_back(nodes_[child].id);
                    return Status::cycle_detected;
                }
            } else {
                colour[frame.node] = black;
                frames.pop_back();
                path.pop_back();
            }
        }
    }
    return Status::ok;
}

Result<std::vector<EventId>> CausalGraph::topological_order() const {
    std::vector<std::uint32_t> indegree(nodes_.size(), 0);
    for (const Node& node : nodes_) {
        for (const std::uint32_t child : node.children) {
            ++indegree[child];
        }
    }

    // Deterministic min-heap key: latest time, then earliest, then id. Concurrency
    // has no natural order, so the tie-break is arbitrary but *repeatable*, and
    // the replay report records that it fired.
    struct Key {
        std::int64_t latest;
        std::int64_t earliest;
        std::uint64_t id;
        std::uint32_t index;
    };
    auto greater = [](const Key& a, const Key& b) {
        return std::tie(a.latest, a.earliest, a.id) > std::tie(b.latest, b.earliest, b.id);
    };
    std::priority_queue<Key, std::vector<Key>, decltype(greater)> ready(greater);

    for (std::uint32_t i = 0; i < nodes_.size(); ++i) {
        if (indegree[i] == 0) {
            ready.push(Key{nodes_[i].interval.latest_ns, nodes_[i].interval.earliest_ns,
                           nodes_[i].id, i});
        }
    }

    std::vector<EventId> order;
    order.reserve(nodes_.size());
    while (!ready.empty()) {
        const Key top = ready.top();
        ready.pop();
        order.push_back(nodes_[top.index].id);
        for (const std::uint32_t child : nodes_[top.index].children) {
            if (--indegree[child] == 0) {
                ready.push(Key{nodes_[child].interval.latest_ns, nodes_[child].interval.earliest_ns,
                               nodes_[child].id, child});
            }
        }
    }

    if (order.size() != nodes_.size()) {
        return Error{Status::cycle_detected, "causal graph contains a cycle"};
    }
    return order;
}

TimeInterval CausalGraph::interval_of(EventId id) const noexcept {
    const std::uint32_t index = index_of(id);
    if (index == static_cast<std::uint32_t>(-1)) return TimeInterval::point(0);
    return nodes_[index].interval;
}

std::vector<EventId> CausalGraph::nodes() const {
    std::vector<EventId> ids;
    ids.reserve(nodes_.size());
    for (const Node& node : nodes_) ids.push_back(node.id);
    return ids;
}

std::vector<EventId> CausalGraph::sinks() const {
    std::vector<EventId> ids;
    for (const Node& node : nodes_) {
        if (node.children.empty()) ids.push_back(node.id);
    }
    return ids;
}

}  // namespace chronos
