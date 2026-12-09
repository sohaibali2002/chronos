// scenario/scenario.cpp -- the scenario parser and the fault injector.
//
// Two halves, both deliberately small:
//
//   1. A line-oriented parser for the scenario language. It is hand-written
//      because a scenario file is operator input and the same reasoning that
//      keeps JSON out of the core applies here: a parser you can read in one
//      sitting has no parser exploits, and its limits (line length, fault count,
//      file size) are visible constants rather than library internals.
//
//   2. The injector. Each fault is a pure function of (current trace, spec, RNG
//      state), which is what makes a scenario reproducible. No fault looks at a
//      clock, an environment variable or a file.

#include "chronos/scenario/scenario.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "chronos/core/rng.hpp"

namespace chronos {
namespace {

// ---------------------------------------------------------------------------
// Small text helpers
// ---------------------------------------------------------------------------

[[nodiscard]] bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) ++begin;
    while (end > begin && is_space(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

/// Decimal only, no sign, no leading '+': a scenario file is not a place for
/// hexadecimal tidiness or locale surprises.
[[nodiscard]] bool parse_unsigned(std::string_view text, std::uint64_t& out) noexcept {
    if (text.empty()) return false;
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    out = value;
    return true;
}

[[nodiscard]] bool parse_signed(std::string_view text, std::int64_t& out) noexcept {
    bool negative = false;
    if (!text.empty() && (text.front() == '-' || text.front() == '+')) {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    std::uint64_t magnitude = 0;
    if (!parse_unsigned(text, magnitude)) return false;
    if (magnitude > static_cast<std::uint64_t>(INT64_MAX)) {
        // Only -INT64_MIN is representable beyond this bound; it is rejected too,
        // because no scenario needs it.
        return false;
    }
    const auto value = static_cast<std::int64_t>(magnitude);
    out = negative ? -value : value;
    return true;
}

[[nodiscard]] std::string line_error(std::uint64_t line, std::string_view what) {
    return "scenario line " + std::to_string(line) + ": " + std::string(what);
}

/// Split `rest` into whitespace-separated tokens.
[[nodiscard]] std::vector<std::string_view> split_tokens(std::string_view rest) {
    std::vector<std::string_view> tokens;
    std::size_t position = 0;
    while (position < rest.size()) {
        while (position < rest.size() && is_space(rest[position])) ++position;
        const std::size_t start = position;
        while (position < rest.size() && !is_space(rest[position])) ++position;
        if (position > start) tokens.push_back(rest.substr(start, position - start));
    }
    return tokens;
}

// ---------------------------------------------------------------------------
// Fault parsing
// ---------------------------------------------------------------------------

Result<FaultSpec> parse_fault(std::string_view rest, std::uint64_t line) {
    const std::vector<std::string_view> tokens = split_tokens(rest);
    if (tokens.empty()) {
        return Error{Status::invalid_argument, line_error(line, "fault needs a kind")};
    }

    FaultSpec fault;
    if (!parse_fault_kind(tokens.front(), fault.kind)) {
        return Error{Status::invalid_argument,
                     line_error(line, "unknown fault kind '" + std::string(tokens.front()) + "'")};
    }

    bool saw_at = false;
    bool saw_by = false;
    bool saw_ns = false;
    bool saw_count = false;

    for (std::size_t i = 1; i < tokens.size(); ++i) {
        const std::string_view token = tokens[i];
        const std::size_t equals = token.find('=');
        if (equals == std::string_view::npos) {
            return Error{Status::invalid_argument,
                         line_error(line, "expected key=value, found '" + std::string(token) + "'")};
        }
        const std::string_view key = token.substr(0, equals);
        const std::string_view value = token.substr(equals + 1);

        if (key == "stream") {
            std::uint64_t stream = 0;
            if (!parse_unsigned(value, stream) || stream > UINT32_MAX) {
                return Error{Status::invalid_argument, line_error(line, "stream must fit uint32")};
            }
            fault.stream = static_cast<StreamId>(stream);
        } else if (key == "at") {
            if (value == "random") {
                fault.at = kNoSequence;
            } else if (!parse_unsigned(value, fault.at)) {
                return Error{Status::invalid_argument,
                             line_error(line, "at must be a position or 'random'")};
            }
            saw_at = true;
        } else if (key == "count") {
            if (!parse_unsigned(value, fault.count) || fault.count == 0) {
                return Error{Status::invalid_argument, line_error(line, "count must be >= 1")};
            }
            saw_count = true;
        } else if (key == "by") {
            std::int64_t by = 0;
            if (!parse_signed(value, by) || by < 0) {
                return Error{Status::invalid_argument, line_error(line, "by must be >= 0")};
            }
            fault.by = static_cast<std::uint64_t>(by);
            saw_by = true;
        } else if (key == "ns") {
            if (!parse_signed(value, fault.ns)) {
                return Error{Status::invalid_argument, line_error(line, "ns must be a signed integer")};
            }
            saw_ns = true;
        } else {
            return Error{Status::invalid_argument,
                         line_error(line, "unknown key '" + std::string(key) + "'")};
        }
    }

    // Kind-specific requirements. Rejecting a key that the kind ignores keeps the
    // file honest: a schedule that says `by=4` on a drop would otherwise read as
    // if the drop were configured when the number silently did nothing.
    switch (fault.kind) {
        case FaultKind::delay:
        case FaultKind::promote:
            if (!saw_by || fault.by == 0) {
                return Error{Status::invalid_argument,
                             line_error(line, std::string(to_string(fault.kind)) +
                                                  " requires by=N, N >= 1")};
            }
            if (saw_ns) {
                return Error{Status::invalid_argument,
                             line_error(line, std::string(to_string(fault.kind)) + " does not take ns=")};
            }
            break;
        case FaultKind::clock_step:
            if (!saw_ns || fault.ns == 0) {
                return Error{Status::invalid_argument,
                             line_error(line, "clock_step requires ns=N, N != 0")};
            }
            if (saw_by) {
                return Error{Status::invalid_argument, line_error(line, "clock_step does not take by=")};
            }
            break;
        case FaultKind::drop:
        case FaultKind::duplicate:
        case FaultKind::reorder:
        case FaultKind::truncate_payload:
            if (saw_ns) {
                return Error{Status::invalid_argument,
                             line_error(line, "ns= is only valid for clock_step")};
            }
            if (saw_by) {
                return Error{Status::invalid_argument, line_error(line, "by= is only valid for delay")};
            }
            break;
    }

    if (!saw_at) {
        return Error{Status::invalid_argument, line_error(line, "fault requires at=N or at=random")};
    }
    if (!saw_count) {
        // Default of one is stated in the reference, not implied by omission in a
        // report: the evidence records the effective count either way.
        fault.count = 1;
    }
    return fault;
}

}  // namespace

std::string_view to_string(FaultKind kind) noexcept {
    switch (kind) {
        case FaultKind::drop:
            return "drop";
        case FaultKind::duplicate:
            return "duplicate";
        case FaultKind::delay:
            return "delay";
        case FaultKind::reorder:
            return "reorder";
        case FaultKind::clock_step:
            return "clock_step";
        case FaultKind::truncate_payload:
            return "truncate_payload";
        case FaultKind::promote:
            return "promote";
    }
    return "unknown";
}

bool parse_fault_kind(std::string_view text, FaultKind& out) noexcept {
    static constexpr std::array<std::pair<std::string_view, FaultKind>, 7> kNames{{
        {"drop", FaultKind::drop},
        {"duplicate", FaultKind::duplicate},
        {"delay", FaultKind::delay},
        {"reorder", FaultKind::reorder},
        {"clock_step", FaultKind::clock_step},
        {"truncate_payload", FaultKind::truncate_payload},
        {"promote", FaultKind::promote},
    }};
    for (const auto& [name, kind] : kNames) {
        if (name == text) {
            out = kind;
            return true;
        }
    }
    return false;
}

Result<ScenarioSpec> parse_scenario(std::string_view text) {
    ScenarioSpec spec;
    std::uint64_t line_number = 0;
    std::size_t position = 0;

    while (position < text.size()) {
        const std::size_t newline = text.find('\n', position);
        const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
        std::string_view line = text.substr(position, end - position);
        position = end + 1;
        ++line_number;

        if (line.size() > kMaxScenarioLineBytes) {
            return Error{Status::invalid_argument,
                         line_error(line_number, "line exceeds 512 bytes")};
        }
        // A '#' anywhere starts a comment: the format has no quoted strings, so
        // there is no way for a comment marker to be part of a value.
        const std::size_t comment = line.find('#');
        if (comment != std::string_view::npos) line = line.substr(0, comment);
        line = trim(line);
        if (line.empty()) continue;

        const std::size_t space = line.find_first_of(" \t");
        const std::string_view keyword = line.substr(0, space);
        const std::string_view rest =
            space == std::string_view::npos ? std::string_view{} : trim(line.substr(space + 1));

        if (keyword == "name") {
            if (rest.empty()) {
                return Error{Status::invalid_argument, line_error(line_number, "name needs text")};
            }
            spec.name = std::string(rest);
        } else if (keyword == "seed") {
            if (!parse_unsigned(rest, spec.seed)) {
                return Error{Status::invalid_argument,
                             line_error(line_number, "seed must be an unsigned integer")};
            }
        } else if (keyword == "expect") {
            ContractId id{};
            if (!parse_contract_code(rest, id)) {
                return Error{Status::invalid_argument,
                             line_error(line_number, "unknown contract code '" + std::string(rest) + "'")};
            }
            spec.expected.push_back(id);
        } else if (keyword == "fault") {
            auto fault = parse_fault(rest, line_number);
            if (!fault.has_value()) return fault.error();
            spec.faults.push_back(fault.value());
            if (spec.faults.size() > kMaxScenarioFaults) {
                return Error{Status::invalid_argument,
                             line_error(line_number, "more than 64 faults in one scenario")};
            }
        } else {
            return Error{Status::invalid_argument,
                         line_error(line_number, "unknown directive '" + std::string(keyword) + "'")};
        }
    }

    if (spec.faults.empty()) {
        return Error{Status::invalid_argument, "scenario contains no faults"};
    }
    return spec;
}

Result<ScenarioSpec> load_scenario(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return Error{Status::io_error, "cannot open scenario file: " + path.string()};
    }
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (text.size() > kMaxScenarioBytes) {
        return Error{Status::invalid_argument, "scenario file exceeds 64 KiB"};
    }
    return parse_scenario(text);
}

// ---------------------------------------------------------------------------
// Injection
// ---------------------------------------------------------------------------

namespace {

/// Positions in `events` that the fault is allowed to touch, in delivery order.
[[nodiscard]] std::vector<std::size_t> candidates_for(const std::vector<EventRecord>& events,
                                                      const FaultSpec& fault) {
    std::vector<std::size_t> candidates;
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (!fault.stream.has_value() || events[i].stream() == fault.stream.value()) {
            candidates.push_back(i);
        }
    }
    return candidates;
}

/// Resolve the fault's positions against the candidates, ascending.
[[nodiscard]] std::vector<std::size_t> choose_positions(const std::vector<std::size_t>& candidates,
                                                        const FaultSpec& fault, Pcg32& rng) {
    std::vector<std::size_t> chosen;
    if (fault.at == kNoSequence) {
        // Seeded sampling without replacement: swap the chosen slot with the last
        // element and shrink, which keeps the draw O(1) and independent of order.
        std::vector<std::size_t> pool = candidates;
        const std::uint64_t take = std::min<std::uint64_t>(fault.count, pool.size());
        for (std::uint64_t i = 0; i < take; ++i) {
            const auto slot = static_cast<std::size_t>(
                rng.between(0, static_cast<std::int64_t>(pool.size()) - 1));
            chosen.push_back(pool[slot]);
            pool[slot] = pool.back();
            pool.pop_back();
        }
        std::sort(chosen.begin(), chosen.end());
        return chosen;
    }
    for (std::uint64_t i = 0; i < fault.count; ++i) {
        const std::uint64_t index = fault.at + i;
        if (index >= candidates.size()) break;  // past the end: touch what exists
        chosen.push_back(candidates[static_cast<std::size_t>(index)]);
    }
    return chosen;
}

void record_affected(FaultEvidence& evidence, std::uint64_t position, EventId source_id) {
    if (evidence.events.size() < kMaxEvidenceEvents) {
        evidence.events.push_back(AffectedEvent{position, source_id});
    }
}

/// `delay`: move the record later in delivery order. Descending order keeps the
/// positions valid, because moving a later record never shifts an earlier index.
void apply_delay(std::vector<EventRecord>& events, const std::vector<std::size_t>& chosen,
                 const FaultSpec& fault, FaultEvidence& evidence) {
    for (auto it = chosen.rbegin(); it != chosen.rend(); ++it) {
        const std::size_t from = *it;
        if (from + 1 >= events.size()) continue;  // nothing to move past
        const std::size_t to = std::min<std::size_t>(from + fault.by, events.size() - 1);
        EventRecord moved = std::move(events[from]);
        events.erase(events.begin() + static_cast<std::ptrdiff_t>(from));
        moved.header().quality |= Quality::reordered;
        record_affected(evidence, to, moved.id());
        events.insert(events.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
        ++evidence.affected;
    }
}

/// `promote`: move the record earlier. Ascending order keeps the positions valid:
/// moving an earlier record shifts only indices after it, which are still to come.
void apply_promote(std::vector<EventRecord>& events, const std::vector<std::size_t>& chosen,
                   const FaultSpec& fault, FaultEvidence& evidence) {
    for (const std::size_t from : chosen) {
        if (from == 0) continue;  // already first
        const std::size_t to = from > fault.by ? from - fault.by : 0;
        EventRecord moved = std::move(events[from]);
        events.erase(events.begin() + static_cast<std::ptrdiff_t>(from));
        moved.header().quality |= Quality::reordered;
        record_affected(evidence, to, moved.id());
        events.insert(events.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
        ++evidence.affected;
    }
}

/// `clock_step`: shift raw ticks and recompute the interval through the domain's
/// calibration, so the record on disk and in memory agree bit for bit.
void apply_clock_step(std::vector<EventRecord>& events, const std::vector<std::size_t>& chosen,
                      const FaultSpec& fault, const ClockDomainRegistry& clocks,
                      FaultEvidence& evidence) {
    Nanoseconds applied_total = 0;
    for (const std::size_t position : chosen) {
        EventRecord& record = events[position];
        const EventHeader& header = record.header();
        const ClockDomain* domain = clocks.find(header.clock_domain);
        if (domain == nullptr) continue;  // an unreadable domain: nothing to shift
        const Nanoseconds resolution = domain->resolution_ns();
        // Whole ticks only: a clock cannot report a step finer than its resolution,
        // and pretending otherwise would put a timestamp on the trace that the
        // hardware could not have produced.
        const Nanoseconds ticks_delta = fault.ns / resolution;
        if (ticks_delta == 0) continue;
        const Ticks shifted = header.raw_ticks + ticks_delta;
        const ClockDomainId domain_id = header.clock_domain;
        const auto interval =
            clocks.interval_of(ClockObservation{domain_id, shifted, 0});
        if (!interval.has_value()) continue;
        record.header().raw_ticks = shifted;
        record.interval() = interval.value();
        applied_total = ticks_delta * resolution;
        record_affected(evidence, position, record.id());
        ++evidence.affected;
    }
    evidence.applied_ns = applied_total;
}

}  // namespace

Result<ScenarioResult> apply_scenario(std::vector<EventRecord> events, const ScenarioSpec& spec,
                                      const ClockDomainRegistry& clocks) {
    ScenarioResult result;
    result.input_events = events.size();

    EventId next_id = 1;
    for (const EventRecord& event : events) next_id = std::max(next_id, event.id() + 1);

    Pcg32 rng(spec.seed);
    std::uint64_t ordinal = 0;
    char detail[192];

    for (const FaultSpec& fault : spec.faults) {
        ++ordinal;
        FaultEvidence evidence;
        evidence.ordinal = ordinal;
        evidence.kind = fault.kind;

        // Positions are resolved against the trace as it stands, which is what
        // makes the schedule a sequence of edits rather than a set of promises.
        const std::vector<std::size_t> candidates = candidates_for(events, fault);
        const std::vector<std::size_t> chosen = choose_positions(candidates, fault, rng);

        switch (fault.kind) {
            case FaultKind::drop: {
                // Capture evidence ascending, erase descending: erasing from the
                // back leaves every remaining index valid.
                for (const std::size_t position : chosen) {
                    record_affected(evidence, position, events[position].id());
                }
                for (auto it = chosen.rbegin(); it != chosen.rend(); ++it) {
                    events.erase(events.begin() + static_cast<std::ptrdiff_t>(*it));
                    ++evidence.affected;
                }
                std::snprintf(detail, sizeof(detail), "removed %llu event(s), stream %s",
                              static_cast<unsigned long long>(evidence.affected),
                              fault.stream.has_value()
                                  ? std::to_string(fault.stream.value()).c_str()
                                  : "any");
                break;
            }
            case FaultKind::duplicate: {
                // Descending: inserting behind an index never disturbs an earlier one.
                for (auto it = chosen.rbegin(); it != chosen.rend(); ++it) {
                    const std::size_t position = *it;
                    EventRecord copy = events[position];
                    copy.header().id = next_id++;
                    copy.header().quality |= Quality::duplicated;
                    record_affected(evidence, position + 1, events[position].id());
                    events.insert(events.begin() + static_cast<std::ptrdiff_t>(position) + 1,
                                  std::move(copy));
                    ++evidence.affected;
                }
                std::snprintf(detail, sizeof(detail), "re-delivered %llu event(s)",
                              static_cast<unsigned long long>(evidence.affected));
                break;
            }
            case FaultKind::delay: {
                apply_delay(events, chosen, fault, evidence);
                std::snprintf(detail, sizeof(detail), "delayed %llu event(s) by %llu position(s)",
                              static_cast<unsigned long long>(evidence.affected),
                              static_cast<unsigned long long>(fault.by));
                break;
            }
            case FaultKind::promote: {
                apply_promote(events, chosen, fault, evidence);
                std::snprintf(detail, sizeof(detail), "promoted %llu event(s) by %llu position(s)",
                              static_cast<unsigned long long>(evidence.affected),
                              static_cast<unsigned long long>(fault.by));
                break;
            }
            case FaultKind::reorder: {
                for (auto it = chosen.rbegin(); it != chosen.rend(); ++it) {
                    const std::size_t position = *it;
                    if (position + 1 >= events.size()) continue;
                    std::swap(events[position], events[position + 1]);
                    events[position].header().quality |= Quality::reordered;
                    events[position + 1].header().quality |= Quality::reordered;
                    record_affected(evidence, position, events[position].id());
                    ++evidence.affected;
                }
                std::snprintf(detail, sizeof(detail), "swapped %llu event(s) with their successor",
                              static_cast<unsigned long long>(evidence.affected));
                break;
            }
            case FaultKind::clock_step: {
                apply_clock_step(events, chosen, fault, clocks, evidence);
                std::snprintf(detail, sizeof(detail),
                              "shifted %llu event(s) by %lld ns (requested %lld ns)",
                              static_cast<unsigned long long>(evidence.affected),
                              static_cast<long long>(evidence.applied_ns),
                              static_cast<long long>(fault.ns));
                break;
            }
            case FaultKind::truncate_payload: {
                for (const std::size_t position : chosen) {
                    std::vector<std::byte> payload = events[position].payload();
                    if (payload.empty()) continue;
                    payload.pop_back();
                    EventHeader header = events[position].header();
                    header.quality |= Quality::truncated;
                    // The stored hash described the bytes that were captured. Once
                    // the bytes are cut, keeping it would make the ledger refuse the
                    // record as a checksum mismatch -- the wrong diagnosis. Zero
                    // tells the writer to hash what it is actually given.
                    header.payload_hash = 0;
                    record_affected(evidence, position, header.id);
                    events[position] = EventRecord(header, events[position].interval(),
                                                   std::move(payload));
                    ++evidence.affected;
                }
                std::snprintf(detail, sizeof(detail), "cut %llu payload(s) short by one byte",
                              static_cast<unsigned long long>(evidence.affected));
                break;
            }
        }

        evidence.detail = detail;
        result.evidence.push_back(std::move(evidence));
    }

    result.events = std::move(events);
    return result;
}

bool expectations_met(std::span<const ContractId> observed, std::span<const ContractId> expected,
                      std::vector<ContractId>* missing, std::vector<ContractId>* extra) {
    if (missing != nullptr) missing->clear();
    if (extra != nullptr) extra->clear();

    std::size_t failures = 0;
    for (const ContractId code : expected) {
        if (std::find(observed.begin(), observed.end(), code) == observed.end()) {
            ++failures;
            if (missing != nullptr) missing->push_back(code);
        }
    }
    for (const ContractId code : observed) {
        if (std::find(expected.begin(), expected.end(), code) == expected.end()) {
            if (extra != nullptr &&
                std::find(extra->begin(), extra->end(), code) == extra->end()) {
                extra->push_back(code);
            }
        }
    }
    return failures == 0;
}

}  // namespace chronos
