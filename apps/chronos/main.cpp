// apps/chronos/main.cpp -- the `chronos` command-line tool.
//
// One binary, eleven subcommands, stable exit codes. The CLI is intentionally
// thin: every command is a short orchestration of library calls, so that
// anything the tool can do, an embedding application can do through the same
// public headers (see doc/reference/api.md).
//
// Exit codes (documented in doc/reference/exit-codes.md):
//   0  success (warnings are still success)
//   1  internal error
//   2  usage error
//   3  I/O error
//   4  corrupt, truncated or unsupported input
//   5  contract violation found
//   6  indeterminate: evidence contradicts itself (e.g. a causal cycle)
//
// Every command that produces a report supports `--json`, and the JSON shape is
// stable: fields are only ever added.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "chronos/adapters/fix.hpp"
#include "chronos/adapters/import.hpp"
#include "chronos/adapters/itch.hpp"
#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/analysis/latency.hpp"
#include "chronos/core/checksum.hpp"
#include "chronos/core/json.hpp"
#include "chronos/core/manifest.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/experiment/compare.hpp"
#include "chronos/gate/gate.hpp"
#include "chronos/invariance/invariance.hpp"
#include "chronos/lab/lab.hpp"
#include "chronos/ledger/segment.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/state/market.hpp"
#include "chronos/scenario/scenario.hpp"
#include "chronos/verify/contract.hpp"

namespace {

using namespace chronos;

constexpr int kExitOk = 0;
constexpr int kExitInternal = 1;
constexpr int kExitUsage = 2;
constexpr int kExitIo = 3;
constexpr int kExitData = 4;
constexpr int kExitViolation = 5;
constexpr int kExitIndeterminate = 6;

// ---------------------------------------------------------------------------
// Argument handling
// ---------------------------------------------------------------------------

/// Minimal, predictable option parser.
///
/// Supports `--key value`, `--key=value`, `--flag`, and positional arguments.
/// No bundling, no abbreviations: an engineering tool should not guess which
/// spelling the operator meant.
struct Args {
    std::map<std::string, std::string> values;
    std::map<std::string, bool> flags;
    std::vector<std::string> positional;

    [[nodiscard]] bool has(const std::string& name) const {
        return values.count(name) != 0 || flags.count(name) != 0;
    }
    [[nodiscard]] std::string get(const std::string& name, const std::string& fallback = {}) const {
        auto it = values.find(name);
        return it == values.end() ? fallback : it->second;
    }
};

Args parse_args(int argc, char** argv, int start) {
    Args args;
    for (int i = start; i < argc; ++i) {
        std::string token = argv[i];
        if (token.size() > 2 && token.rfind("--", 0) == 0) {
            const std::size_t equals = token.find('=');
            if (equals != std::string::npos) {
                args.values[token.substr(2, equals - 2)] = token.substr(equals + 1);
            } else if (token == "--json" || token == "--lookahead" || token == "--help") {
                // Known switches never consume the next token, so a positional
                // path can follow them.
                args.flags[token.substr(2)] = true;
            } else if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
                args.values[token.substr(2)] = argv[++i];
            } else {
                args.flags[token.substr(2)] = true;
            }
        } else {
            args.positional.push_back(token);
        }
    }
    return args;
}

int exit_code_for(Status status) {
    switch (status) {
        case Status::ok:
            return kExitOk;
        case Status::io_error:
            return kExitIo;
        case Status::corrupt_data:
        case Status::unsupported:
        case Status::duplicate:
            return kExitData;
        case Status::contract_violation:
            return kExitViolation;
        case Status::cycle_detected:
        case Status::indeterminate:
        // An uncalibrated clock domain surfaces as `not_found` from the read
        // path. That is not a bug and not a usage error: it means the question
        // "what order did these events happen in?" has no answer for this
        // trace, which is exactly what exit 6 means.
        case Status::not_found:
            return kExitIndeterminate;
        case Status::invalid_argument:
            return kExitUsage;
        default:
            return kExitInternal;
    }
}

void complain(const std::string& message) {
    std::fprintf(stderr, "chronos: %s\n", message.c_str());
}

bool parse_u64(std::string_view text, std::uint64_t& out) {
    if (text.empty()) return false;
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

std::string human_ns(Nanoseconds value) {
    char buffer[64];
    const double ns = static_cast<double>(value);
    if (value >= 1'000'000'000) {
        std::snprintf(buffer, sizeof(buffer), "%.3f s", ns / 1e9);
    } else if (value >= 1'000'000) {
        std::snprintf(buffer, sizeof(buffer), "%.3f ms", ns / 1e6);
    } else if (value >= 1'000) {
        std::snprintf(buffer, sizeof(buffer), "%.3f us", ns / 1e3);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%lld ns", static_cast<long long>(value));
    }
    return buffer;
}

// ---------------------------------------------------------------------------
// Trace loading
// ---------------------------------------------------------------------------

/// A segment read fully into memory, plus whatever went wrong reading it.
///
/// Loading the whole trace is a deliberate limit: proof-based ordering needs the
/// full event set before it can schedule, and the CLI is an analysis tool. The
/// library's `SegmentReader` streams, so an embedder with larger-than-memory
/// traces can design around it; the CLI states the limit rather than pretending.
struct LoadedTrace {
    std::vector<EventRecord> events;
    ClockDomainRegistry clocks;
    SegmentHeader header;
    ScanStats stats;
    Status status{Status::ok};
    std::string reason;
};

LoadedTrace load_trace(const std::string& path) {
    LoadedTrace loaded;
    auto reader = SegmentReader::open(path, loaded.clocks);
    if (!reader.has_value()) {
        loaded.status = reader.error().code;
        loaded.reason = reader.error().detail;
        return loaded;
    }
    loaded.header = reader.value()->header();

    EventRecord record;
    for (;;) {
        auto next = reader.value()->next(record);
        if (!next.has_value()) {
            loaded.status = next.error().code;
            loaded.reason = next.error().detail;
            break;
        }
        if (!next.value()) break;
        loaded.events.push_back(record);
    }
    loaded.stats = reader.value()->stats();
    if (loaded.status == Status::ok && loaded.stats.truncated) {
        loaded.status = Status::corrupt_data;
        loaded.reason = loaded.stats.reason;
    }
    return loaded;
}

struct SchemaCount {
    SchemaId schema{SchemaId::none};
    std::uint64_t count{0};
};

// ---------------------------------------------------------------------------
// Replay target used by `replay`
// ---------------------------------------------------------------------------

/// Applies payloads to state and records what it saw. No contracts: use `verify`
/// for that. Separating the two keeps `replay` fast on large traces.
class StateTarget final : public ReplayTarget {
public:
    [[nodiscard]] Status on_event(const EventView& view) override {
        if (view.header == nullptr) return Status::invalid_argument;
        ++events_;
        auto payload = decode_payload(view.header->schema, view.payload);
        if (!payload.has_value()) {
            ++undecodable_;
            return Status::ok;
        }
        if (std::holds_alternative<Decision>(payload.value())) {
            // Decisions carry sequence evidence even though they change no state.
            state_.observe_delivery(*view.header);
            ++decisions_;
            return Status::ok;
        }
        const Status applied = state_.apply(*view.header, payload.value(), view.interval);
        if (applied != Status::ok) ++rejected_;
        return Status::ok;
    }

    [[nodiscard]] std::uint64_t events() const noexcept { return events_; }
    [[nodiscard]] std::uint64_t decisions() const noexcept { return decisions_; }
    [[nodiscard]] std::uint64_t rejected() const noexcept { return rejected_; }
    [[nodiscard]] std::uint64_t undecodable() const noexcept { return undecodable_; }
    [[nodiscard]] const MarketState& state() const noexcept { return state_; }

private:
    MarketState state_{};
    std::uint64_t events_{0};
    std::uint64_t decisions_{0};
    std::uint64_t rejected_{0};
    std::uint64_t undecodable_{0};
};

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

void print_usage() {
    std::printf(
        "chronos %s -- causal execution verification\n"
        "\n"
        "usage: chronos <command> [options]\n"
        "\n"
        "commands:\n"
        "  ingest  --out FILE [--events N] [--seed S] [--gap-every N] [--lookahead]\n"
        "          [--manifest FILE]        generate a synthetic trace segment\n"
        "  ingest  --adapter itch --input FILE --out FILE [--mold-udp64]\n"
        "          [--day-start NS] [--tape-uncertainty NS] [--price-decimals N]\n"
        "                                  read a TotalView-ITCH 5.0 capture\n"
        "  ingest  --adapter fix --input FILE --out FILE [--symbols SYM=ID,...]\n"
        "          [--price-decimals N]      read a FIX 4.4 session capture\n"
        "  inspect FILE                    summarise a segment: clocks, counts, gaps\n"
        "  replay  FILE [--ordering P] [--max-events N] [--require-proven-order]\n"
        "                                  replay and print final state fingerprints\n"
        "  verify  FILE [--ordering P] [--allow CF-01,...] [--max-events N]\n"
        "                                  run the temporal contracts; exit 5 on violation\n"
        "  compare BASELINE CANDIDATE [--ordering P]\n"
        "                                  classify the difference between two traces\n"
        "  scenario BASE --spec FILE --out FILE\n"
        "                                  inject a fault schedule; verify exit 5 when an\n"
        "                                  expected contract does not fire\n"
        "  lab     FILE --spec FILE [--manifest FILE]\n"
        "                                  replay one trace under several declared\n"
        "                                  variants; exit 5 when a variant diverges\n"
        "  autopsy FILE [--ordering P]     latency distributions measured from the trace\n"
        "  manifest FILE [--out FILE]      print (or write) the run manifest\n"
        "  gate    [--root DIR] [--manifest FILE]\n"
        "  invariance FILE [--variants N] [--ordering P]\n"
        "                                  run the section 16.4 acceptance criteria;\n"
        "                                  exit 5 when any criterion is unmet\n"
        "  version                         print version and build information\n"
        "\n"
        "ordering policies: captured | evidence_only (default) | conservative\n"
        "global options:    --json        machine-readable output\n"
        "\n"
        "exit codes: 0 ok, 1 internal, 2 usage, 3 io, 4 corrupt input, 5 contract\n"
        "            violation, 6 indeterminate\n",
        std::string(library_version()).c_str());
}

int cmd_version() {
    std::printf("chronos %s\n", std::string(library_version()).c_str());
    std::printf("ledger format version: %u\n", kLedgerFormatVersion);
#if defined(__clang__)
    std::printf("compiler: clang %d.%d.%d\n", __clang_major__, __clang_minor__,
                __clang_patchlevel__);
#elif defined(__GNUC__)
    std::printf("compiler: gcc %d.%d.%d\n", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#elif defined(_MSC_VER)
    std::printf("compiler: msvc %d\n", _MSC_VER);
#else
    std::printf("compiler: unknown\n");
#endif
    std::printf("c++ standard: %ld\n", static_cast<long>(__cplusplus));
    return kExitOk;
}

// `ingest --adapter itch|fix`: read a real capture and write a segment.
//
// Kept apart from the synthetic path because the two accept different options
// and, more importantly, have different failure stories: a synthetic trace is
// wrong only if the generator is wrong, while a capture can be *incomplete*
// without being corrupt. `rejected` is reported, never silently absorbed.
int ingest_real(const Args& args, const std::string& adapter, const std::string& out) {
    const std::string input = args.get("input");
    if (input.empty()) {
        complain("--adapter " + adapter + " requires --input FILE");
        return kExitUsage;
    }
    // Refuse to accept a generator option that would otherwise be ignored: a
    // silently ignored `--seed 7` reads as "the trace is reproducible from
    // seed 7" when in fact the seed never mattered.
    for (const char* generator_option : {"events", "seed", "gap-every", "lookahead"}) {
        if (args.has(generator_option)) {
            complain(std::string("--") + generator_option + " applies only to --adapter synthetic");
            return kExitUsage;
        }
    }

    std::uint64_t price_decimals = 4;
    if (args.has("price-decimals")) {
        if (!parse_u64(args.get("price-decimals"), price_decimals) || price_decimals > 9) {
            complain("--price-decimals must be an integer between 0 and 9");
            return kExitUsage;
        }
    }

    auto bytes = read_file_bytes(input);
    if (!bytes.has_value()) {
        complain(bytes.error().detail);
        return exit_code_for(bytes.error().code);
    }

    Manifest provenance;
    ImportReport report;
    Status status = Status::ok;

    if (adapter == "itch") {
        ItchConfig config;
        config.price_decimals = static_cast<std::uint32_t>(price_decimals);
        config.mold_udp64 = args.has("mold-udp64");

        std::uint64_t value = 0;
        if (args.has("day-start")) {
            if (!parse_u64(args.get("day-start"), value)) {
                complain("--day-start must be nanoseconds since the epoch");
                return kExitUsage;
            }
            config.day_start_ns = static_cast<Nanoseconds>(value);
        }
        if (args.has("tape-uncertainty")) {
            if (!parse_u64(args.get("tape-uncertainty"), value)) {
                complain("--tape-uncertainty must be nanoseconds");
                return kExitUsage;
            }
            config.tape_uncertainty_ns = static_cast<Nanoseconds>(value);
        }
        status = import_itch(bytes.value(), config, out, &provenance, &report);
    } else if (adapter == "fix") {
        FixConfig config;
        config.price_decimals = static_cast<std::uint32_t>(price_decimals);

        // "--symbols AAPL=7,MSFT=8": the table that decides which instrument id
        // an order belongs to. Without it the adapter hashes the symbol, which
        // is deterministic but will not match ids from another source.
        const std::string symbols = args.get("symbols");
        std::size_t start = 0;
        while (start < symbols.size()) {
            std::size_t stop = symbols.find(',', start);
            if (stop == std::string::npos) stop = symbols.size();
            const std::string entry = symbols.substr(start, stop - start);
            start = stop + 1;
            if (entry.empty()) continue;
            const std::size_t equals = entry.find('=');
            if (equals == std::string::npos || equals == 0 || equals + 1 == entry.size()) {
                complain("--symbols entries must look like SYMBOL=ID");
                return kExitUsage;
            }
            std::uint64_t id = 0;
            if (!parse_u64(entry.substr(equals + 1), id)) {
                complain("--symbols ids must be unsigned integers");
                return kExitUsage;
            }
            config.instruments.emplace_back(entry.substr(0, equals),
                                            static_cast<InstrumentId>(id));
        }
        status = import_fix(bytes.value(), config, out, &provenance, &report);
    } else {
        complain("unknown adapter '" + adapter + "' (expected synthetic, itch or fix)");
        return kExitUsage;
    }

    if (status != Status::ok) {
        complain(std::string("ingest failed: ") + std::string(to_string(status)));
        return exit_code_for(status);
    }

    if (args.has("manifest")) {
        const Status written = provenance.write(args.get("manifest"));
        if (written != Status::ok) {
            complain("cannot write manifest");
            return kExitIo;
        }
    }

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "ingest");
        json.field("adapter", adapter);
        json.field("input", input);
        json.field("out", out);
        json.field("bytes_read", static_cast<std::uint64_t>(bytes.value().size()));
        json.field("records_seen", report.records_seen);
        json.field("events", report.events_emitted);
        json.field("skipped", report.skipped);
        json.field("rejected", report.rejected);
        json.field("extra_events", report.extra_events_from_one_record);
        json.key("by_type");
        json.begin_object();
        for (const auto& [type, count] : report.by_type) {
            json.field(type, count);
        }
        json.end_object();
        json.key("notes");
        json.begin_array();
        for (const std::string& note : report.notes) json.value(note);
        json.end_array();
        json.field("manifest_fingerprint", provenance.fingerprint());
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return kExitOk;
    }

    std::printf("adapter: %s\n", adapter.c_str());
    std::printf("input: %s (%zu bytes)\n", input.c_str(), bytes.value().size());
    std::printf("records: %llu  events: %llu  skipped: %llu  rejected: %llu\n",
                static_cast<unsigned long long>(report.records_seen),
                static_cast<unsigned long long>(report.events_emitted),
                static_cast<unsigned long long>(report.skipped),
                static_cast<unsigned long long>(report.rejected));
    std::printf("out: %s\n", out.c_str());
    for (const std::string& note : report.notes) {
        std::printf("note: %s\n", note.c_str());
    }
    if (report.notes_suppressed > 0) {
        std::printf("note: %llu further note(s) suppressed\n",
                    static_cast<unsigned long long>(report.notes_suppressed));
    }
    if (report.rejected > 0) {
        std::printf(
            "warning: %llu record(s) could not be mapped; the capture is incomplete or out of "
            "order there\n",
            static_cast<unsigned long long>(report.rejected));
    }
    return kExitOk;
}

int cmd_ingest(const Args& args) {
    const std::string out = args.get("out");
    if (out.empty()) {
        complain("ingest requires --out FILE");
        return kExitUsage;
    }

    const std::string adapter = args.get("adapter", "synthetic");
    if (adapter != "synthetic") return ingest_real(args, adapter, out);

    SyntheticConfig config;
    if (args.has("events")) {
        std::uint64_t events = 0;
        if (!parse_u64(args.get("events"), events) || events > 10'000'000u) {
            complain("--events must be a positive integer no greater than 10000000");
            return kExitUsage;
        }
        config.events = static_cast<std::uint32_t>(events);
    }
    if (args.has("seed")) {
        std::uint64_t seed = 0;
        if (!parse_u64(args.get("seed"), seed)) {
            complain("--seed must be an unsigned integer");
            return kExitUsage;
        }
        config.seed = seed;
    }
    if (args.has("gap-every")) {
        std::uint64_t every = 0;
        if (!parse_u64(args.get("gap-every"), every) || every > 1'000'000u) {
            complain("--gap-every must be an unsigned integer");
            return kExitUsage;
        }
        config.gap_every = static_cast<std::uint32_t>(every);
    }
    config.plant_lookahead = args.has("lookahead");

    Manifest provenance;
    const Status status = write_synthetic_segment(config, out, &provenance);
    if (status != Status::ok) {
        complain(std::string("ingest failed: ") + std::string(to_string(status)));
        return exit_code_for(status);
    }

    if (args.has("manifest")) {
        const Status written = provenance.write(args.get("manifest"));
        if (written != Status::ok) {
            complain("cannot write manifest");
            return kExitIo;
        }
    }

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "ingest");
        json.field("out", out);
        json.field("seed", config.seed);
        json.field("events_requested", static_cast<std::uint64_t>(config.events));
        json.field("gap_every", static_cast<std::uint64_t>(config.gap_every));
        json.field("lookahead", config.plant_lookahead);
        json.field("manifest_fingerprint", provenance.fingerprint());
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return kExitOk;
    }

    std::printf("wrote %s\n", out.c_str());
    std::printf("  events requested: %u\n", config.events);
    std::printf("  seed:             %llu\n", static_cast<unsigned long long>(config.seed));
    std::printf("  planted gap:      %s\n", config.gap_every == 0 ? "no" : "yes");
    std::printf("  planted lookahead:%s\n", config.plant_lookahead ? " yes" : " no");
    std::printf("  manifest fp:      %s\n", provenance.fingerprint().c_str());
    return kExitOk;
}

int cmd_inspect(const Args& args) {
    if (args.positional.empty()) {
        complain("inspect requires a segment path");
        return kExitUsage;
    }
    const std::string path = args.positional.front();
    LoadedTrace loaded = load_trace(path);
    if (loaded.status != Status::ok) {
        complain("cannot read " + path + ": " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        // Inspection is exactly the command you run on a damaged trace, so the
        // partial report below is still printed before the exit code.
    }

    std::map<std::uint32_t, std::uint64_t> schema_counts;
    std::map<StreamId, std::uint64_t> stream_counts;
    std::map<StreamId, std::uint64_t> sequence_gaps;
    std::map<StreamId, std::uint64_t> last_sequence;
    std::uint64_t missing_messages = 0;
    TimeInterval span{};
    bool have_span = false;

    for (const EventRecord& event : loaded.events) {
        ++schema_counts[static_cast<std::uint32_t>(event.header().schema)];
        ++stream_counts[event.stream()];
        if (!have_span) {
            span = event.interval();
            have_span = true;
        } else {
            span = span.hull(event.interval());
        }
        if (event.header().source_sequence != kNoSequence) {
            auto it = last_sequence.find(event.stream());
            if (it != last_sequence.end() && event.header().source_sequence > it->second + 1) {
                ++sequence_gaps[event.stream()];
                missing_messages += event.header().source_sequence - it->second - 1;
            }
            last_sequence[event.stream()] = std::max(it == last_sequence.end() ? 0 : it->second,
                                                     event.header().source_sequence);
        }
    }

    auto graph = build_dependency_graph(loaded.events);
    std::vector<EventId> cycle;
    const bool graph_ok = graph.has_value();
    const bool acyclic = graph_ok && graph.value().graph.find_cycle(cycle) == Status::ok;
    const DependencyReport* deps = graph_ok ? &graph.value().report : nullptr;

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "inspect");
        json.field("path", path);
        json.field("status", to_string(loaded.status));
        json.field("reason", loaded.reason);
        json.field("segment_id", loaded.header.segment_id);
        json.field("created_ns", loaded.header.created_ns);
        json.field("label", loaded.header.label);
        json.field("events", static_cast<std::uint64_t>(loaded.events.size()));
        json.field("blocks_read", loaded.stats.blocks_read);
        json.field("bytes_read", loaded.stats.bytes_read);
        json.field("truncated", loaded.stats.truncated);
        json.field("checksum_failed", loaded.stats.checksum_failed);
        json.field("clock_domains", static_cast<std::uint64_t>(loaded.clocks.size()));
        if (have_span) {
            json.field("span_start_ns", span.earliest_ns);
            json.field("span_end_ns", span.latest_ns);
        }
        json.field("graph_acyclic", acyclic);
        json.field("graph_edges",
                   static_cast<std::uint64_t>(graph_ok ? graph.value().graph.edge_count() : 0));
        // The dependency account: how much of the graph each kind of evidence
        // proves, and every defect that kept a provable edge out. Zeroed when
        // construction failed, since nothing was proven in that case.
        json.field("sequence_edges", deps ? deps->sequence_edges : 0);
        json.field("semantic_edges", deps ? deps->semantic_edges : 0);
        json.field("missing_origins", deps ? deps->missing_origins : 0);
        json.field("duplicate_submissions", deps ? deps->duplicate_submissions : 0);
        json.field("duplicate_sequences", deps ? deps->duplicate_sequences : 0);
        json.field("dependency_defects_truncated", deps ? deps->defects_truncated : false);
        json.key("schemas");
        json.begin_object();
        for (const auto& [schema, count] : schema_counts) {
            json.field(std::to_string(schema), count);
        }
        json.end_object();
        json.key("streams");
        json.begin_object();
        for (const auto& [stream, count] : stream_counts) {
            json.field(std::to_string(stream), count);
        }
        json.end_object();
        json.field("missing_messages", missing_messages);
        json.key("sequence_gaps");
        json.begin_object();
        for (const auto& [stream, count] : sequence_gaps) {
            json.field(std::to_string(stream), count);
        }
        json.end_object();
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return loaded.status == Status::ok ? kExitOk : exit_code_for(loaded.status);
    }

    std::printf("segment:      %s\n", path.c_str());
    std::printf("segment id:   %llu\n", static_cast<unsigned long long>(loaded.header.segment_id));
    std::printf("created:      %lld ns since epoch\n",
                static_cast<long long>(loaded.header.created_ns));
    std::printf("label:        %s\n", loaded.header.label.empty() ? "(none)" : loaded.header.label.c_str());
    std::printf("status:       %s", std::string(to_string(loaded.status)).c_str());
    if (!loaded.reason.empty()) std::printf(" (%s)", loaded.reason.c_str());
    std::printf("\n");
    std::printf("events:       %zu\n", loaded.events.size());
    std::printf("blocks:       %llu\n", static_cast<unsigned long long>(loaded.stats.blocks_read));
    if (have_span) {
        std::printf("time span:    %s .. %s  (width %s)\n", human_ns(span.earliest_ns).c_str(),
                    human_ns(span.latest_ns).c_str(), human_ns(span.width()).c_str());
    }
    std::printf("clock domains: %zu\n", loaded.clocks.size());
    for (const ClockDomain& domain : loaded.clocks.domains()) {
        std::printf("  [%u] %-16s resolution %s, floor %s, calibrations %zu\n", domain.id(),
                    domain.name().c_str(), human_ns(domain.resolution_ns()).c_str(),
                    human_ns(domain.base_uncertainty_ns()).c_str(), domain.calibrations().size());
    }
    std::printf("streams:      %zu, sequence holes: ", stream_counts.size());
    std::uint64_t gaps = 0;
    for (const auto& entry : sequence_gaps) gaps += entry.second;
    std::printf("%llu (%llu messages missing)\n", static_cast<unsigned long long>(gaps),
                static_cast<unsigned long long>(missing_messages));
    std::printf("proof graph:  %s", graph_ok ? (acyclic ? "acyclic" : "CYCLE") : "unavailable");
    if (graph_ok) {
        std::printf(", %llu edges over %llu nodes\n",
                    static_cast<unsigned long long>(graph.value().graph.edge_count()),
                    static_cast<unsigned long long>(graph.value().graph.node_count()));
        // Two lines rather than one long one: the reader wants to know both
        // "how much is proven" and "what could not be", and mixing them into a
        // single sentence makes the second half easy to skip.
        std::printf("dependencies: %llu from sequence numbers, %llu from order references\n",
                    static_cast<unsigned long long>(deps->sequence_edges),
                    static_cast<unsigned long long>(deps->semantic_edges));
        std::printf("defects:      %llu missing order origins, %llu duplicate submissions, "
                    "%llu duplicate sequence numbers%s\n",
                    static_cast<unsigned long long>(deps->missing_origins),
                    static_cast<unsigned long long>(deps->duplicate_submissions),
                    static_cast<unsigned long long>(deps->duplicate_sequences),
                    deps->defects_truncated ? " (examples truncated)" : "");
    } else {
        std::printf("\n");
    }
    std::printf("schemas:\n");
    for (const auto& [schema, count] : schema_counts) {
        std::printf("  %-6u %llu\n", schema, static_cast<unsigned long long>(count));
    }
    return loaded.status == Status::ok ? kExitOk : exit_code_for(loaded.status);
}

int cmd_replay(const Args& args) {
    if (args.positional.empty()) {
        complain("replay requires a segment path");
        return kExitUsage;
    }
    OrderingPolicy policy = OrderingPolicy::evidence_only;
    if (args.has("ordering") && !parse_ordering_policy(args.get("ordering"), policy)) {
        complain("unknown ordering policy; use captured, evidence_only or conservative");
        return kExitUsage;
    }
    ReplayPolicy options;
    options.ordering = policy;
    // Opt-in strictness: by default a replay reports how much of its order was a
    // choice; with this flag it refuses to make such a choice at all (exit 6,
    // indeterminate, before the ambiguous event is dispatched).
    options.require_proven_order = args.has("require-proven-order");
    // `captured` replays the file's own order and makes no ordering claim, so
    // the two flags ask for opposite things. Refusing the combination is better
    // than silently honouring one of them.
    if (policy == OrderingPolicy::captured && options.require_proven_order) {
        complain("--require-proven-order cannot be combined with --ordering captured");
        return kExitUsage;
    }
    if (args.has("max-events")) {
        std::uint64_t max_events = 0;
        if (!parse_u64(args.get("max-events"), max_events)) {
            complain("--max-events must be an unsigned integer");
            return kExitUsage;
        }
        options.max_events = max_events;
    }

    LoadedTrace loaded = load_trace(args.positional.front());
    if (loaded.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        return exit_code_for(loaded.status);
    }

    ReplaySession session(std::move(loaded.events), loaded.clocks);
    StateTarget target;
    const ReplayReport report = session.run(target, options);

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "replay");
        json.field("ordering", to_string(policy));
        json.field("outcome", to_string(report.outcome));
        json.field("events_dispatched", report.events_dispatched);
        json.field("timers_dispatched", report.timers_dispatched);
        json.field("tie_break_decisions", report.tie_break_decisions);
        json.field("proven_pairs", report.proven_pairs);
        json.field("assumed_pairs", report.assumed_pairs);
        json.field("choice_points", report.choice_points);
        json.field("max_choice_width", report.max_choice_width);
        json.field("ties_by_edge", report.ties.proven_edge);
        json.field("ties_by_primary_stamp", report.ties.primary_stamp);
        json.field("ties_by_secondary_stamp", report.ties.secondary_stamp);
        json.field("ties_by_id", report.ties.lower_id);
        json.field("tie_examples_truncated", report.ties.truncated);
        json.field("target_errors", report.target_errors);
        json.field("decisions", target.decisions());
        json.field("state_digest", target.state().state_digest());
        json.field("knowledge_hash", target.state().knowledge_hash());
        json.field("filled_volume", target.state().orders().filled_volume());
        json.field("live_orders", static_cast<std::uint64_t>(target.state().orders().live_count()));
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return exit_code_for(report.outcome);
    }

    std::printf("replay:       %s ordering\n", std::string(to_string(policy)).c_str());
    std::printf("events:       %llu dispatched\n",
                static_cast<unsigned long long>(report.events_dispatched));
    std::printf("decisions:    %llu\n", static_cast<unsigned long long>(target.decisions()));
    std::printf("ties broken:  %llu (adjacent events whose intervals overlap)\n",
                static_cast<unsigned long long>(report.tie_break_decisions));
    // The proof account. Printed for proof-based orderings; a captured replay
    // claims nothing about order, so the zeros there are meaningful, not a bug.
    std::printf("ordering:     %llu pairs proven by an edge, %llu assumed\n",
                static_cast<unsigned long long>(report.proven_pairs),
                static_cast<unsigned long long>(report.assumed_pairs));
    std::printf("choices:      %llu steps with more than one legal event (widest %llu)\n",
                static_cast<unsigned long long>(report.choice_points),
                static_cast<unsigned long long>(report.max_choice_width));
    // Why those choices went the way they did. A run whose ties are mostly
    // `by id` is ordered by capture identity, which is stable but not evidence;
    // a run with many `by edge` ties is one where the trace itself separated
    // the alternatives and the tie-break merely confirmed it.
    std::printf("tie reasons:  %llu by edge, %llu by primary stamp, %llu by secondary stamp, "
                "%llu by id\n",
                static_cast<unsigned long long>(report.ties.proven_edge),
                static_cast<unsigned long long>(report.ties.primary_stamp),
                static_cast<unsigned long long>(report.ties.secondary_stamp),
                static_cast<unsigned long long>(report.ties.lower_id));
    std::printf("filled volume:%llu\n",
                static_cast<unsigned long long>(target.state().orders().filled_volume()));
    std::printf("live orders:  %zu\n", target.state().orders().live_count());
    std::printf("state digest: %016llx\n",
                static_cast<unsigned long long>(target.state().state_digest()));
    std::printf("knowledge:    %016llx\n",
                static_cast<unsigned long long>(target.state().knowledge_hash()));
    std::printf("reducer:      holes=%llu recovered=%llu regressions=%llu unknown_orders=%llu illegal=%llu\n",
                static_cast<unsigned long long>(target.state().stats().sequence_gaps),
                static_cast<unsigned long long>(target.state().stats().sequence_recovered),
                static_cast<unsigned long long>(target.state().stats().sequence_regressions),
                static_cast<unsigned long long>(target.state().stats().unknown_orders),
                static_cast<unsigned long long>(target.state().stats().illegal_transitions));
    std::printf("missing msgs: %llu (order-independent)\n",
                static_cast<unsigned long long>(target.state().missing_messages()));
    if (report.outcome != Status::ok) {
        std::printf("outcome:      %s (%s)\n", std::string(to_string(report.outcome)).c_str(),
                    report.reason.c_str());
    }
    return exit_code_for(report.outcome);
}

int cmd_verify(const Args& args) {
    if (args.positional.empty()) {
        complain("verify requires a segment path");
        return kExitUsage;
    }
    OrderingPolicy policy = OrderingPolicy::evidence_only;
    if (args.has("ordering") && !parse_ordering_policy(args.get("ordering"), policy)) {
        complain("unknown ordering policy; use captured, evidence_only or conservative");
        return kExitUsage;
    }

    std::vector<ContractId> allowed;
    if (args.has("allow")) {
        std::string list = args.get("allow");
        std::size_t start = 0;
        while (start <= list.size()) {
            const std::size_t comma = list.find(',', start);
            const std::string token =
                list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!token.empty()) {
                ContractId id{};
                if (!parse_contract_code(token, id)) {
                    complain("unrecognised contract code: " + token);
                    return kExitUsage;
                }
                allowed.push_back(id);
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }

    LoadedTrace loaded = load_trace(args.positional.front());
    if (loaded.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        return exit_code_for(loaded.status);
    }

    Verifier verifier;
    ReplaySession session(std::move(loaded.events), loaded.clocks);
    ReplayPolicy options;
    options.ordering = policy;
    if (args.has("max-events")) {
        std::uint64_t max_events = 0;
        if (!parse_u64(args.get("max-events"), max_events)) {
            complain("--max-events must be an unsigned integer");
            return kExitUsage;
        }
        options.max_events = max_events;
    }
    const ReplayReport report = session.run(verifier, options);
    const std::size_t acknowledged = verifier.acknowledge(allowed);
    const VerificationSummary summary = verifier.summary();

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "verify");
        json.field("ordering", to_string(policy));
        json.field("replay_outcome", to_string(report.outcome));
        json.field("events", summary.events);
        json.field("decisions", summary.decisions);
        json.field("violations", summary.violations);
        json.field("warnings", summary.warnings);
        json.field("acknowledged", static_cast<std::uint64_t>(acknowledged));
        json.field("state_digest", summary.state_digest);
        json.key("findings");
        json.begin_array();
        for (const Violation& violation : verifier.violations()) {
            json.begin_object();
            json.field("code", contract_code(violation.contract));
            json.field("contract", to_string(violation.contract));
            json.field("severity", to_string(violation.severity));
            json.field("event", violation.event);
            json.field("stream", static_cast<std::uint64_t>(violation.stream));
            json.field("at_ns", violation.at_ns);
            json.field("detail", violation.detail);
            json.end_object();
        }
        json.end_array();
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return summary.violations > 0 ? kExitViolation : kExitOk;
    }

    std::printf("verify:       %s ordering, %llu events, %llu decisions\n",
                std::string(to_string(policy)).c_str(),
                static_cast<unsigned long long>(summary.events),
                static_cast<unsigned long long>(summary.decisions));
    if (verifier.violations().empty()) {
        std::printf("findings:     none\n");
    } else {
        std::printf("findings:\n");
        for (const Violation& violation : verifier.violations()) {
            std::printf("  %-6s %-10s event %-6llu stream %-3u %s\n",
                        std::string(contract_code(violation.contract)).c_str(),
                        std::string(to_string(violation.severity)).c_str(),
                        static_cast<unsigned long long>(violation.event),
                        static_cast<unsigned int>(violation.stream), violation.detail.c_str());
        }
    }
    if (acknowledged != 0) {
        std::printf("acknowledged: %zu warning(s) suppressed by --allow\n", acknowledged);
    }
    std::printf("summary:      %llu violation(s), %llu warning(s), %llu missing message(s)\n",
                static_cast<unsigned long long>(summary.violations),
                static_cast<unsigned long long>(summary.warnings),
                static_cast<unsigned long long>(verifier.state().missing_messages()));
    std::printf("state digest: %016llx\n",
                static_cast<unsigned long long>(summary.state_digest));

    if (summary.violations > 0) return kExitViolation;
    return report.outcome == Status::ok ? kExitOk : exit_code_for(report.outcome);
}

int cmd_scenario(const Args& args) {
    if (args.positional.empty()) {
        complain("scenario requires a base segment path");
        return kExitUsage;
    }
    if (!args.has("spec")) {
        complain("scenario requires --spec FILE");
        return kExitUsage;
    }
    if (!args.has("out")) {
        complain("scenario requires --out FILE");
        return kExitUsage;
    }

    const auto spec = load_scenario(args.get("spec"));
    if (!spec.has_value()) {
        complain("scenario file rejected: " + spec.error().detail);
        return spec.error().code == Status::io_error ? kExitIo : kExitUsage;
    }

    LoadedTrace base = load_trace(args.positional.front());
    if (base.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(base.status)) + " (" +
                 base.reason + ")");
        return exit_code_for(base.status);
    }
    const std::uint64_t base_events = static_cast<std::uint64_t>(base.events.size());

    auto injected = apply_scenario(std::move(base.events), spec.value(), base.clocks);
    if (!injected.has_value()) {
        complain("cannot apply scenario: " + injected.error().detail);
        return kExitUsage;
    }

    SegmentOptions options;
    options.label = "scenario:" + spec.value().name;
    auto writer = SegmentWriter::create(args.get("out"), base.clocks, options);
    if (!writer.has_value()) {
        complain("cannot create " + args.get("out") + ": " + writer.error().detail);
        return kExitIo;
    }
    for (const EventRecord& event : injected.value().events) {
        const auto appended = writer.value()->append(event.header(), event.payload());
        if (!appended.has_value()) {
            complain("cannot write event: " + appended.error().detail);
            return kExitIo;
        }
    }
    if (writer.value()->finalize() != Status::ok) {
        complain("cannot finalize " + args.get("out"));
        return kExitIo;
    }

    // Verify the damage in capture order. A delivery fault is a property of the
    // order the system saw; the default reconstruction policy would infer the
    // true order and repair the very thing the scenario injects.
    Verifier verifier;
    ReplaySession session(injected.value().events, base.clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport report = session.run(verifier, policy);

    struct CodeCount {
        ContractId id{ContractId::sequence_gap};
        std::uint64_t count{0};
    };
    std::vector<ContractId> observed;
    std::vector<CodeCount> counts;
    for (const Violation& violation : verifier.violations()) {
        bool seen = false;
        for (CodeCount& entry : counts) {
            if (entry.id == violation.contract) {
                ++entry.count;
                seen = true;
                break;
            }
        }
        if (!seen) {
            counts.push_back(CodeCount{violation.contract, 1});
            observed.push_back(violation.contract);
        }
    }

    std::vector<ContractId> missing;
    std::vector<ContractId> extra;
    const bool met = expectations_met(observed, spec.value().expected, &missing, &extra);

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "scenario");
        json.field("name", spec.value().name);
        json.field("seed", spec.value().seed);
        json.field("base", args.positional.front());
        json.field("out", args.get("out"));
        json.field("ordering", to_string(policy.ordering));
        json.field("replay_outcome", to_string(report.outcome));
        json.field("events_in", base_events);
        json.field("events_out", static_cast<std::uint64_t>(injected.value().events.size()));

        json.key("faults");
        json.begin_array();
        for (const FaultEvidence& evidence : injected.value().evidence) {
            json.begin_object();
            json.field("ordinal", evidence.ordinal);
            json.field("kind", to_string(evidence.kind));
            json.field("affected", evidence.affected);
            json.field("applied_ns", evidence.applied_ns);
            json.field("detail", evidence.detail);
            json.key("positions");
            json.begin_array();
            for (const AffectedEvent& event : evidence.events) json.value(event.position);
            json.end_array();
            json.end_object();
        }
        json.end_array();

        json.key("observed");
        json.begin_array();
        for (const CodeCount& entry : counts) {
            json.begin_object();
            json.field("code", contract_code(entry.id));
            json.field("contract", to_string(entry.id));
            json.field("count", entry.count);
            json.end_object();
        }
        json.end_array();

        json.key("expectations");
        json.begin_object();
        json.field("met", met);
        json.key("expected");
        json.begin_array();
        for (const ContractId code : spec.value().expected) json.value(contract_code(code));
        json.end_array();
        json.key("missing");
        json.begin_array();
        for (const ContractId code : missing) json.value(contract_code(code));
        json.end_array();
        json.key("extra");
        json.begin_array();
        for (const ContractId code : extra) json.value(contract_code(code));
        json.end_array();
        json.end_object();
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return met ? kExitOk : kExitViolation;
    }

    std::printf("scenario:     %s (seed %llu)\n", spec.value().name.c_str(),
                static_cast<unsigned long long>(spec.value().seed));
    std::printf("events:       %llu in, %llu out\n",
                static_cast<unsigned long long>(base_events),
                static_cast<unsigned long long>(injected.value().events.size()));
    std::printf("faults:\n");
    for (const FaultEvidence& evidence : injected.value().evidence) {
        std::printf("  %llu %-17s %s\n", static_cast<unsigned long long>(evidence.ordinal),
                    std::string(to_string(evidence.kind)).c_str(), evidence.detail.c_str());
    }
    if (counts.empty()) {
        std::printf("findings:     none\n");
    } else {
        std::printf("findings:\n");
        for (const CodeCount& entry : counts) {
            std::printf("  %-6s %-22s %llu\n", std::string(contract_code(entry.id)).c_str(),
                        std::string(to_string(entry.id)).c_str(),
                        static_cast<unsigned long long>(entry.count));
        }
    }
    if (spec.value().expected.empty()) {
        std::printf("expectations: none stated\n");
    } else if (met) {
        std::printf("expectations: met (%zu of %zu)\n", spec.value().expected.size(),
                    spec.value().expected.size());
    } else {
        std::printf("expectations: NOT met\n");
        for (const ContractId code : missing) {
            std::printf("  missing %s %s\n", std::string(contract_code(code)).c_str(),
                        std::string(to_string(code)).c_str());
        }
    }
    if (!extra.empty()) {
        std::printf("also observed (not predicted):");
        for (const ContractId code : extra) {
            std::printf(" %s", std::string(contract_code(code)).c_str());
        }
        std::printf("\n");
    }
    std::printf("wrote:        %s\n", args.get("out").c_str());

    return met ? kExitOk : kExitViolation;
}

int cmd_compare(const Args& args) {
    if (args.positional.size() < 2) {
        complain("compare requires two segment paths: BASELINE CANDIDATE");
        return kExitUsage;
    }
    OrderingPolicy policy = OrderingPolicy::evidence_only;
    if (args.has("ordering") && !parse_ordering_policy(args.get("ordering"), policy)) {
        complain("unknown ordering policy; use captured, evidence_only or conservative");
        return kExitUsage;
    }

    LoadedTrace baseline = load_trace(args.positional[0]);
    LoadedTrace candidate = load_trace(args.positional[1]);
    for (const LoadedTrace* loaded : {&baseline, &candidate}) {
        if (loaded->status != Status::ok) {
            complain("cannot read trace: " + std::string(to_string(loaded->status)) + " (" +
                     loaded->reason + ")");
            return exit_code_for(loaded->status);
        }
    }

    auto baseline_outcome = replay_outcome(baseline.events, baseline.clocks, policy);
    auto candidate_outcome = replay_outcome(candidate.events, candidate.clocks, policy);
    if (!baseline_outcome.has_value()) {
        complain("baseline replay failed: " + baseline_outcome.error().detail);
        return exit_code_for(baseline_outcome.error().code);
    }
    if (!candidate_outcome.has_value()) {
        complain("candidate replay failed: " + candidate_outcome.error().detail);
        return exit_code_for(candidate_outcome.error().code);
    }

    const CompareReport report = compare_runs(baseline_outcome.value(), candidate_outcome.value());

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "compare");
        json.field("ordering", to_string(policy));
        json.field("verdict", to_string(report.verdict));
        json.field("first_divergence", static_cast<std::uint64_t>(report.first_divergence));
        json.field("differing_decisions", report.differing_decisions);
        json.field("timing_differences", report.timing_differences);
        json.field("baseline", baseline_outcome.value().trace_fingerprint);
        json.field("candidate", candidate_outcome.value().trace_fingerprint);
        json.field("summary", report.summary);
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return kExitOk;
    }

    std::printf("%s", render_comparison(report).c_str());
    std::printf("baseline:  %s (%llu decisions)\n",
                baseline_outcome.value().trace_fingerprint.c_str(),
                static_cast<unsigned long long>(baseline_outcome.value().decisions.size()));
    std::printf("candidate: %s (%llu decisions)\n",
                candidate_outcome.value().trace_fingerprint.c_str(),
                static_cast<unsigned long long>(candidate_outcome.value().decisions.size()));
    return kExitOk;
}

int cmd_autopsy(const Args& args) {
    if (args.positional.empty()) {
        complain("autopsy requires a segment path");
        return kExitUsage;
    }
    LoadedTrace loaded = load_trace(args.positional.front());
    if (loaded.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        return exit_code_for(loaded.status);
    }

    const TraceLatencyReport report = measure_latencies(loaded.events);

    struct Row {
        const LatencySeries* series;
    };
    const Row rows[] = {{&report.submit_to_ack}, {&report.decision_to_submit},
                        {&report.ack_to_fill}};

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "autopsy");
        json.field("unpaired_acks", report.unpaired_acks);
        json.field("unpaired_fills", report.unpaired_fills);
        json.key("series");
        json.begin_array();
        for (const Row& row : rows) {
            const LatencySeries& series = *row.series;
            json.begin_object();
            json.field("name", series.name);
            json.field("samples", series.samples());
            json.field("p50_lower_ns", series.lower_bound_ns.percentile(50));
            json.field("p99_lower_ns", series.lower_bound_ns.percentile(99));
            json.field("p99_9_lower_ns", series.lower_bound_ns.percentile(99.9));
            json.field("p50_upper_ns", series.upper_bound_ns.percentile(50));
            json.field("max_upper_ns", series.upper_bound_ns.max());
            json.end_object();
        }
        json.end_array();
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return kExitOk;
    }

    std::printf("autopsy:      %s\n", args.positional.front().c_str());
    for (const Row& row : rows) {
        const LatencySeries& series = *row.series;
        if (series.samples() == 0) {
            std::printf("%-18s no paired samples\n", series.name.c_str());
            continue;
        }
        std::printf("%-18s n=%-6llu lower p50=%-10s p99=%-10s p99.9=%-10s | upper p50=%-10s max=%s\n",
                    series.name.c_str(), static_cast<unsigned long long>(series.samples()),
                    human_ns(static_cast<Nanoseconds>(series.lower_bound_ns.percentile(50))).c_str(),
                    human_ns(static_cast<Nanoseconds>(series.lower_bound_ns.percentile(99))).c_str(),
                    human_ns(static_cast<Nanoseconds>(series.lower_bound_ns.percentile(99.9))).c_str(),
                    human_ns(static_cast<Nanoseconds>(series.upper_bound_ns.percentile(50))).c_str(),
                    human_ns(static_cast<Nanoseconds>(series.upper_bound_ns.max())).c_str());
    }
    if (report.unpaired_acks != 0 || report.unpaired_fills != 0) {
        std::printf("unpaired:     %llu ack(s), %llu fill(s) reference orders absent from the trace\n",
                    static_cast<unsigned long long>(report.unpaired_acks),
                    static_cast<unsigned long long>(report.unpaired_fills));
    }
    return kExitOk;
}

int cmd_manifest(const Args& args) {
    if (args.positional.empty()) {
        complain("manifest requires a segment path");
        return kExitUsage;
    }
    const std::string path = args.positional.front();
    LoadedTrace loaded = load_trace(path);
    if (loaded.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        return exit_code_for(loaded.status);
    }

    Fnv1a64 hash;
    for (const EventRecord& event : loaded.events) {
        std::byte bytes[16];
        for (int i = 0; i < 8; ++i) {
            bytes[i] = static_cast<std::byte>((event.id() >> (8 * i)) & 0xFFu);
            bytes[8 + static_cast<std::size_t>(i)] =
                static_cast<std::byte>((event.header().payload_hash >> (8 * i)) & 0xFFu);
        }
        hash.update(std::span<const std::byte>(bytes, 16));
    }
    char fingerprint[17];
    std::snprintf(fingerprint, sizeof(fingerprint), "%016llx",
                  static_cast<unsigned long long>(hash.value()));

    Manifest manifest;
    manifest.set("chronos.version", std::string(library_version()));
    manifest.set("ledger.format_version", std::to_string(kLedgerFormatVersion));
    manifest.set("trace.segment_id", std::to_string(loaded.header.segment_id));
    manifest.set("trace.created_ns", std::to_string(loaded.header.created_ns));
    manifest.set("trace.label", loaded.header.label);
    manifest.set("trace.events", std::to_string(loaded.events.size()));
    manifest.set("trace.bytes", std::to_string(loaded.stats.bytes_read));
    manifest.set("trace.fingerprint", fingerprint);
    manifest.set("trace.clock_domains", std::to_string(loaded.clocks.size()));
    manifest.set("trace.truncated", loaded.stats.truncated ? "true" : "false");

    if (args.has("out")) {
        const Status written = manifest.write(args.get("out"));
        if (written != Status::ok) {
            complain("cannot write manifest");
            return kExitIo;
        }
        std::printf("wrote %s (fingerprint %s)\n", args.get("out").c_str(),
                    manifest.fingerprint().c_str());
        return kExitOk;
    }
    std::printf("%s", manifest.serialize().c_str());
    return kExitOk;
}

int cmd_lab(const Args& args) {
    if (args.positional.empty()) {
        complain("lab requires a segment path");
        return kExitUsage;
    }
    if (!args.has("spec")) {
        complain("lab requires --spec FILE");
        return kExitUsage;
    }

    const auto spec = load_lab(args.get("spec"));
    if (!spec.has_value()) {
        complain("cannot read lab spec: " + spec.error().detail);
        return exit_code_for(spec.error().code);
    }

    // The trace is loaded once and shared by every variant: the lab's whole
    // claim is that all architectures saw the same evidence, so re-reading the
    // file per variant would weaken that claim for no gain.
    LoadedTrace loaded = load_trace(args.positional.front());
    if (loaded.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        return exit_code_for(loaded.status);
    }

    const auto report = run_lab(loaded.events, loaded.clocks, spec.value());
    if (!report.has_value()) {
        complain("lab run failed: " + report.error().detail);
        return exit_code_for(report.error().code);
    }

    // The manifest is written before the verdict is returned, so a failed
    // experiment still leaves the record that says what was assumed.
    Manifest manifest;
    if (args.has("manifest")) {
        manifest = lab_manifest(report.value());
        const Status written = manifest.write(args.get("manifest"));
        if (written != Status::ok) {
            complain("cannot write manifest to " + args.get("manifest"));
            return kExitIo;
        }
    }

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "lab");
        json.field("lab", report.value().lab_name);
        json.field("trace_fingerprint", report.value().trace_fingerprint);
        json.field("trace_events", report.value().trace_events);
        json.field("semantics_preserved", report.value().semantics_preserved);
        json.key("variants");
        json.begin_array();
        for (const VariantOutcome& outcome : report.value().variants) {
            json.begin_object();
            json.field("name", outcome.spec.name);
            json.field("ordering", to_string(outcome.spec.ordering));
            json.field("latency_ns", outcome.spec.latency);
            json.field("queue", to_string(outcome.spec.queue));
            json.field("queue_ahead", outcome.spec.queue_ahead);
            json.field("traded", outcome.spec.traded);
            json.field("price_tolerance", outcome.spec.price_tolerance);
            json.field("quantity_tolerance", outcome.spec.quantity_tolerance);
            json.field("verdict", to_string(outcome.verdict));
            json.field("preserves_semantics", preserves_semantics(outcome.verdict));
            json.field("decisions", static_cast<std::uint64_t>(outcome.run.decisions.size()));
            json.field("differing_decisions", outcome.differing_decisions);
            json.field("timing_differences", outcome.timing_differences);
            json.field("orders", outcome.execution.orders);
            json.field("filled", outcome.execution.filled);
            json.field("requested", outcome.execution.requested);
            json.field("unfilled", outcome.execution.unfilled);
            json.field("execution_label", outcome.execution.label);
            json.field("note", outcome.note);
            json.end_object();
        }
        json.end_array();
        if (args.has("manifest")) {
            json.field("manifest_fingerprint", manifest.fingerprint());
        }
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return report.value().semantics_preserved ? kExitOk : kExitViolation;
    }

    std::printf("%s", render_lab_report(report.value()).c_str());
    if (args.has("manifest")) {
        std::printf("manifest: %s (fingerprint %s)\n", args.get("manifest").c_str(),
                    manifest.fingerprint().c_str());
    }
    // A divergent variant is the failure the operator asked to test for, so it
    // uses the violation exit code rather than a plain non-zero one.
    return report.value().semantics_preserved ? kExitOk : kExitViolation;
}

// ---------------------------------------------------------------------------
// gate
// ---------------------------------------------------------------------------

/// `gate` -- run section 16.4 of the design document against this build.
///
/// This is the one command whose *non*-zero exit is a statement about the build
/// rather than about the input file: "this binary does not satisfy the
/// specification it claims to implement". That is why it uses the contract
/// violation code (5) rather than a generic failure, and why it prints the whole
/// table before exiting -- an operator fixing one criterion needs to see the
/// other nine at the same time.
///
/// Exit codes:
///   0  every criterion met
///   1  the gate itself could not run (an interior invariant failed)
///   3  the manifest could not be written
///   5  at least one criterion unmet
int cmd_invariance(const Args& args) {
    if (args.positional.empty()) {
        complain("invariance requires a segment path");
        return kExitUsage;
    }

    InvarianceOptions options;
    if (args.has("variants")) {
        std::uint64_t variants = 0;
        if (!parse_u64(args.get("variants"), variants) || variants == 0 || variants > 4096) {
            complain("--variants must be between 1 and 4096");
            return kExitUsage;
        }
        options.variants = static_cast<std::uint32_t>(variants);
    }
    if (args.has("ordering")) {
        OrderingPolicy policy = OrderingPolicy::evidence_only;
        if (!parse_ordering_policy(args.get("ordering"), policy)) {
            complain("unknown ordering policy: " + args.get("ordering"));
            return kExitUsage;
        }
        // The invariance run only needs the *preference*; the required causality
        // is the graph's, not the policy name's. `captured` is not a preference
        // among legal choices (it is a claim about the file), so it is refused
        // here rather than silently mapped to another order.
        if (policy == OrderingPolicy::captured) {
            complain("--ordering captured makes no ordering choice and cannot be varied");
            return kExitUsage;
        }
        options.tie = policy == OrderingPolicy::conservative ? CausalTieBreak::earliest
                                                            : CausalTieBreak::evidence;
    }

    LoadedTrace loaded = load_trace(args.positional.front());
    if (loaded.status != Status::ok) {
        complain("cannot read trace: " + std::string(to_string(loaded.status)) + " (" +
                 loaded.reason + ")");
        return exit_code_for(loaded.status);
    }

    ReplaySession session(std::move(loaded.events), loaded.clocks);
    const auto report = check_invariance(session, options);
    if (!report.has_value()) {
        complain("invariance could not run: " + report.error().detail);
        return exit_code_for(report.error().code);
    }
    const InvarianceReport& result = report.value();

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "invariance");
        json.field("verdict", to_string(result.verdict));
        json.field("variants_run", static_cast<std::uint64_t>(result.variants_run));
        json.field("exhaustive", result.exhaustive);
        json.field("baseline_decisions", result.baseline_decisions);
        json.field("divergence_count", static_cast<std::uint64_t>(result.divergences.size()));
        json.end_object();
        std::printf("%s\n", json.text().c_str());
    } else {
        std::printf("verdict:      %s\n", std::string(to_string(result.verdict)).c_str());
        std::printf("variants:     %u run%s\n", result.variants_run,
                    result.exhaustive ? " (the only admissible order)" : "");
        std::printf("decisions:    %llu under the baseline order\n",
                    static_cast<unsigned long long>(result.baseline_decisions));
        for (const Divergence& divergence : result.divergences) {
            std::printf("  variant %u, decision %llu: %s\n", divergence.variant,
                        static_cast<unsigned long long>(divergence.ordinal),
                        divergence.detail.c_str());
        }
        if (result.verdict == InvarianceVerdict::invariant && !result.exhaustive) {
            // Say what was actually checked. "Invariant" over a sample is a
            // useful finding and a different claim from invariance over all
            // extensions; the run must not blur the two.
            std::printf("note:         invariant across the variants tried, not across all "
                        "admissible orders\n");
        }
        if (!result.reason.empty()) {
            std::printf("reason:       %s\n", result.reason.c_str());
        }
    }

    // A divergent decision is not a tool failure: the trace is fine and the
    // question was answered. Exit 6 keeps it out of "clean" pipelines, which is
    // where a caller who asked "is this determined?" wants it.
    if (result.verdict == InvarianceVerdict::blocked) return kExitIndeterminate;
    return result.verdict == InvarianceVerdict::varies ? kExitIndeterminate : kExitOk;
}

int cmd_gate(const Args& args) {
    GateConfig config;
    if (args.has("root")) {
        config.repository_root = args.get("root");
    }

    const auto report = run_acceptance_gate(config);
    if (!report.has_value()) {
        complain("gate could not run: " + report.error().detail);
        return kExitInternal;
    }

    // Written before the verdict, so an unmet criterion still leaves the record
    // of what was checked and what was missing.
    Manifest manifest;
    if (args.has("manifest")) {
        manifest = gate_manifest(report.value());
        const Status written = manifest.write(args.get("manifest"));
        if (written != Status::ok) {
            complain("cannot write manifest to " + args.get("manifest"));
            return kExitIo;
        }
    }

    if (args.has("json")) {
        JsonWriter json;
        json.begin_object();
        json.field("command", "gate");
        json.field("root", config.repository_root.string());
        json.field("total", static_cast<std::uint64_t>(report.value().results.size()));
        json.field("met_count", static_cast<std::uint64_t>(report.value().met_count));
        json.field("all_met", report.value().all_met);
        json.key("criteria");
        json.begin_array();
        for (const GateResult& result : report.value().results) {
            json.begin_object();
            json.field("id", result.code);
            json.field("requirement", result.requirement);
            json.field("met", result.met);
            json.field("evidence", result.evidence);
            json.end_object();
        }
        json.end_array();
        if (args.has("manifest")) {
            json.field("manifest_fingerprint", manifest.fingerprint());
        }
        json.end_object();
        std::printf("%s\n", json.text().c_str());
        return report.value().all_met ? kExitOk : kExitViolation;
    }

    std::printf("%s", render_gate_report(report.value()).c_str());
    if (args.has("manifest")) {
        std::printf("manifest: %s (fingerprint %s)\n", args.get("manifest").c_str(),
                    manifest.fingerprint().c_str());
    }
    return report.value().all_met ? kExitOk : kExitViolation;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return kExitUsage;
    }
    const std::string command = argv[1];
    const Args args = parse_args(argc, argv, 2);

    if (command == "version" || command == "--version") return cmd_version();
    if (command == "help" || command == "--help" || command == "-h") {
        print_usage();
        return kExitOk;
    }
    if (command == "ingest") return cmd_ingest(args);
    if (command == "inspect") return cmd_inspect(args);
    if (command == "replay") return cmd_replay(args);
    if (command == "verify") return cmd_verify(args);
    if (command == "compare") return cmd_compare(args);
    if (command == "scenario") return cmd_scenario(args);
    if (command == "lab") return cmd_lab(args);
    if (command == "autopsy") return cmd_autopsy(args);
    if (command == "manifest") return cmd_manifest(args);
    if (command == "gate") return cmd_gate(args);
    if (command == "invariance") return cmd_invariance(args);

    complain("unknown command: " + command);
    print_usage();
    return kExitUsage;
}
