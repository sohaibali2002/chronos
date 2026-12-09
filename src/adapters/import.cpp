// adapters/import.cpp -- shared plumbing for the real-data adapters.
//
// Everything here is the dull half of ingesting a capture: getting bytes off
// disk, writing the parsed result as a segment, and recording in a manifest
// what happened to every record. The interesting half -- interpreting the wire
// -- lives in itch.cpp and fix.cpp. Keeping the dull half in one place is the
// point: an accounting bug fixed here is fixed for both adapters at once.

#include "chronos/adapters/import.hpp"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <utility>

#include "chronos/ledger/segment.hpp"

namespace chronos {

// -- the report -------------------------------------------------------------

/// Notes are operator-facing prose: which framing was assumed, which projection
/// was applied, why a record produced no event. They never influence control
/// flow, so their wording may change between versions -- but they must stay
/// bounded, or a pathological capture (a million unknown references) would grow
/// the report without limit. Past `kMaxImportNotes` a note is counted in
/// `notes_suppressed` rather than dropped silently: the summary says "64 shown,
/// N more happened" instead of pretending the rest did not occur.
void ImportReport::note(std::string text) {
    if (notes.size() < kMaxImportNotes) {
        notes.push_back(std::move(text));
    } else {
        ++notes_suppressed;
    }
}

// -- bytes off disk ---------------------------------------------------------

/// Read a capture file whole, in binary, exactly as it sits on disk.
///
/// Why binary and not text mode: a capture opened in text mode on Windows gets
/// its 0x0D0A sequences rewritten, which shifts every byte offset the framing
/// layer reports and can even corrupt a binary protocol's payload. A capture
/// adapter needs the bytes as they landed.
///
/// Why the whole file and not a streaming loop: the parsers index into the
/// buffer by offset (error messages name the byte), and MoldUDP64 elements are
/// scattered through it. A capture is at most a few hundred MB, which fits
/// comfortably; when a streaming parser is needed, both adapters' framing
/// layers are the only code that has to change.
Result<std::vector<std::byte>> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        // `std::strerror` because "cannot open" without a reason sends the
        // operator looking at the wrong thing (permissions vs. missing file).
        return Error{Status::io_error,
                     "cannot open " + path.string() + ": " + std::strerror(errno)};
    }

    // Measure first so the buffer is allocated once, then read exactly that
    // much and verify. A short read (the file shrank, the disk lied) is an
    // error, not a smaller capture: silently accepting a truncated file would
    // look identical to a truncated *capture*, which is a finding, not a
    // hiccup.
    stream.seekg(0, std::ios::end);
    const std::streamoff size = stream.tellg();
    if (size < 0) {
        return Error{Status::io_error, "cannot measure " + path.string()};
    }
    stream.seekg(0, std::ios::beg);

    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!bytes.empty()) {
        stream.read(reinterpret_cast<char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
        if (!stream) {
            return Error{Status::io_error, "short read from " + path.string()};
        }
    }
    return bytes;
}

// -- the segment, and the manifest that says where it came from -------------

/// Write a parsed capture as a ledger segment and fill the provenance manifest.
///
/// The writer refuses to overwrite an existing file (a ledger segment is
/// append-only by nature, and silently replacing one would destroy evidence),
/// so a repeated command fails loudly instead of quietly doubling the trace.
///
/// `label` ("itch" / "fix") lands in the segment header so `chronos inspect`
/// can say which adapter produced it. When `provenance` is non-null it receives
/// the full accounting -- every counter the report kept, one entry per wire
/// message type, the event and byte counts, the declared clock domains -- so a
/// run manifest states where its evidence came from *and what was not kept*.
/// `rejected` and `skipped` are recorded with the same care as `events`:
/// a manifest that only said "1200 events" would be the overclaim this whole
/// layer exists to prevent.
Status write_imported_segment(const ImportedTrace& trace, const std::filesystem::path& path,
                              std::string_view label, Manifest* provenance) {
    SegmentOptions options;
    options.label = std::string(label);

    auto writer = SegmentWriter::create(path, trace.clocks, options);
    if (!writer.has_value()) return writer.error().code;

    // Append in parse order. The events are already ordered by the adapter's
    // timestamp; the ledger preserves that order exactly and CRC-protects each
    // block, so what is read back is what was written.
    for (const EventRecord& event : trace.events) {
        auto appended =
            writer.value()->append(event.header(), std::span<const std::byte>(event.payload()));
        if (!appended.has_value()) return appended.error().code;
    }

    // Finalize writes the footer and the index. The destructor finalizes when
    // it still can, but an explicit check keeps the contract visible: a
    // footer-less file is refused by readers, and rightly so.
    const Status finalized = writer.value()->finalize();
    if (finalized != Status::ok) return finalized;

    if (provenance != nullptr) {
        const ImportReport& report = trace.report;
        provenance->set("adapter", report.adapter);
        // The accounting identity, recorded field by field:
        //   records_seen + extra_events_from_one_record
        //     == events_emitted + skipped + rejected
        // A reader can check the manifest against itself without the capture.
        provenance->set("adapter.records_seen", std::to_string(report.records_seen));
        provenance->set("adapter.events_emitted", std::to_string(report.events_emitted));
        provenance->set("adapter.skipped", std::to_string(report.skipped));
        provenance->set("adapter.rejected", std::to_string(report.rejected));
        provenance->set("adapter.extra_events", std::to_string(report.extra_events_from_one_record));
        // Per-type counts, so "far fewer events than expected" can be diagnosed
        // from the manifest alone: if every 'A' arrived but no 'E' did, the
        // capture is the problem, not the parser.
        for (const auto& [type, count] : report.by_type) {
            provenance->set("adapter.type." + type, std::to_string(count));
        }
        provenance->set("trace.events", std::to_string(writer.value()->event_count()));
        provenance->set("trace.bytes", std::to_string(writer.value()->bytes_written()));
        provenance->set("trace.clock_domains", std::to_string(trace.clocks.size()));
        provenance->set("trace.label", std::string(label));
        // Pinned so a manifest read years later says which writer made it.
        provenance->set("chronos.version", std::string(library_version()));
    }
    return Status::ok;
}

}  // namespace chronos
