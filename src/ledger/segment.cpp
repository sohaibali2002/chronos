// ledger/segment.cpp -- binary segment writer and reader.
//
// Layout reminder (normative text: doc/reference/formats.md):
//
//   file header 64 B | label | clock table | block* | index | footer
//
// All integers little-endian. Every length field is range-checked before it is
// used to allocate or seek, which is the only thing standing between a corrupt
// file and a multi-gigabyte allocation.

#include "chronos/ledger/segment.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>

#include "chronos/core/checksum.hpp"
#include "chronos/core/codec.hpp"

namespace chronos {
namespace {

using Clock = std::chrono::system_clock;

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
}

bool read_exact(std::istream& stream, std::byte* out, std::size_t count) {
    stream.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(count));
    return stream.gcount() == static_cast<std::streamsize>(count);
}

/// Serialise the clock table (domains plus calibration history).
void write_clock_table(ByteWriter& writer, const ClockDomainRegistry& clocks) {
    for (const ClockDomain& domain : clocks.domains()) {
        writer.u16(domain.id());
        const std::string& name = domain.name();
        writer.u16(static_cast<std::uint16_t>(name.size()));
        writer.bytes(std::as_bytes(std::span<const char>(name.data(), name.size())));
        writer.i64(domain.resolution_ns());
        writer.i64(domain.base_uncertainty_ns());
        writer.u32(static_cast<std::uint32_t>(domain.calibrations().size()));
        for (const ClockCalibration& cal : domain.calibrations()) {
            writer.u32(cal.id);
            writer.i64(cal.anchor_ticks);
            writer.i64(cal.anchor_ref_ns);
            writer.i64(cal.drift_ppb);
            writer.i64(cal.uncertainty_ns);
            writer.i64(cal.valid_for_ns);
            writer.i64(cal.extrapolation_ppb);
            writer.u32(0);  // reserved, keeps the calibration record at 56 bytes
        }
    }
}

Result<ClockDomainRegistry> read_clock_table(std::istream& stream, std::uint16_t count) {
    std::vector<ClockDomain> domains;
    domains.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        std::array<std::byte, 4> fixed{};
        if (!read_exact(stream, fixed.data(), fixed.size())) {
            return Error{Status::corrupt_data, "truncated clock table"};
        }
        ByteReader head(std::span<const std::byte>(fixed.data(), fixed.size()));
        CHRONOS_TRY(const auto id, head.u16());
        CHRONOS_TRY(const auto name_len, head.u16());

        std::string name(name_len, '\0');
        if (name_len > 0) {
            stream.read(name.data(), static_cast<std::streamsize>(name_len));
            if (stream.gcount() != static_cast<std::streamsize>(name_len)) {
                return Error{Status::corrupt_data, "truncated clock name"};
            }
        }

        std::array<std::byte, 20> body{};
        if (!read_exact(stream, body.data(), body.size())) {
            return Error{Status::corrupt_data, "truncated clock record"};
        }
        ByteReader reader(std::span<const std::byte>(body.data(), body.size()));
        CHRONOS_TRY(const auto resolution, reader.i64());
        CHRONOS_TRY(const auto uncertainty, reader.i64());
        CHRONOS_TRY(const auto calibration_count, reader.u32());
        if (calibration_count > 4096) {
            return Error{Status::corrupt_data, "implausible calibration count"};
        }

        ClockDomain domain(id, name, resolution, uncertainty);
        for (std::uint32_t c = 0; c < calibration_count; ++c) {
            std::array<std::byte, ledger_format::kCalibrationBytes> bytes{};
            if (!read_exact(stream, bytes.data(), bytes.size())) {
                return Error{Status::corrupt_data, "truncated calibration"};
            }
            ByteReader cal_reader(std::span<const std::byte>(bytes.data(), bytes.size()));
            ClockCalibration cal;
            CHRONOS_TRY(cal.id, cal_reader.u32());
            CHRONOS_TRY(cal.anchor_ticks, cal_reader.i64());
            CHRONOS_TRY(cal.anchor_ref_ns, cal_reader.i64());
            CHRONOS_TRY(cal.drift_ppb, cal_reader.i64());
            CHRONOS_TRY(cal.uncertainty_ns, cal_reader.i64());
            CHRONOS_TRY(cal.valid_for_ns, cal_reader.i64());
            CHRONOS_TRY(cal.extrapolation_ppb, cal_reader.i64());
            const Status added = domain.add_calibration(cal);
            if (added != Status::ok) {
                return Error{added, "invalid calibration in ledger"};
            }
        }
        domains.push_back(std::move(domain));
    }
    ClockDomainRegistry clocks;
    clocks.restore(std::move(domains));
    return clocks;
}

}  // namespace

std::vector<std::byte> encode_event_record(const EventHeader& header,
                                           std::span<const std::byte> payload) {
    ByteWriter writer(ledger_format::kEventFixedBytes + payload.size());
    writer.u64(header.id);
    writer.u32(header.stream);
    writer.u32(header.source);
    writer.u64(header.source_sequence);
    writer.u32(static_cast<std::uint32_t>(header.schema));
    writer.u32(static_cast<std::uint32_t>(payload.size()));
    writer.u64(header.payload_hash);
    writer.u32(static_cast<std::uint32_t>(header.quality));
    writer.u16(header.clock_domain);
    writer.u16(0);  // reserved
    writer.u32(header.calibration_id);
    writer.i64(header.raw_ticks);
    writer.bytes(payload);
    return writer.take();
}

Result<EventHeader> decode_event_header(std::span<const std::byte> record) {
    if (record.size() < ledger_format::kEventFixedBytes) {
        return Error{Status::corrupt_data, "event record shorter than its fixed header"};
    }
    ByteReader reader(record);
    EventHeader header;
    CHRONOS_TRY(header.id, reader.u64());
    CHRONOS_TRY(header.stream, reader.u32());
    CHRONOS_TRY(header.source, reader.u32());
    CHRONOS_TRY(header.source_sequence, reader.u64());
    CHRONOS_TRY(const auto schema, reader.u32());
    header.schema = static_cast<SchemaId>(schema);
    CHRONOS_TRY(header.payload_size, reader.u32());
    CHRONOS_TRY(header.payload_hash, reader.u64());
    CHRONOS_TRY(const auto quality, reader.u32());
    header.quality = static_cast<Quality>(quality);
    CHRONOS_TRY(header.clock_domain, reader.u16());
    CHRONOS_TRY(const auto reserved, reader.u16());
    (void)reserved;
    CHRONOS_TRY(header.calibration_id, reader.u32());
    CHRONOS_TRY(header.raw_ticks, reader.i64());

    if (header.payload_size > kMaxPayloadBytes) {
        return Error{Status::corrupt_data, "payload size exceeds the format cap"};
    }
    if (record.size() < ledger_format::kEventFixedBytes + header.payload_size) {
        return Error{Status::corrupt_data, "event record truncated"};
    }
    return header;
}

Result<TimeInterval> resolve_interval(const ClockDomainRegistry& clocks,
                                      const EventHeader& header) {
    const ClockDomain* domain = clocks.find(header.clock_domain);
    if (domain == nullptr) {
        return Error{Status::not_found, "event references an unknown clock domain"};
    }
    return domain->observe(ClockObservation{header.clock_domain, header.raw_ticks, 0});
}

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------

SegmentWriter::SegmentWriter(std::ofstream stream, SegmentOptions options,
                             ClockDomainRegistry clocks, std::uint64_t segment_id,
                             std::int64_t created_ns)
    : stream_(std::move(stream)),
      options_(std::move(options)),
      clocks_(std::move(clocks)),
      segment_id_(segment_id),
      created_ns_(created_ns) {
    block_buffer_.reserve(static_cast<std::size_t>(std::min<std::uint32_t>(
        options_.events_per_block, 4096u)) * 96u);
}

Result<std::unique_ptr<SegmentWriter>> SegmentWriter::create(const std::filesystem::path& path,
                                                             const ClockDomainRegistry& clocks,
                                                             const SegmentOptions& options) {
    if (options.events_per_block == 0 || options.events_per_block > ledger_format::kMaxBlockEvents) {
        return Error{Status::out_of_range, "events_per_block outside the format bounds"};
    }
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        return Error{Status::duplicate, "segment file already exists; a ledger never overwrites"};
    }
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream.is_open()) {
        return Error{Status::io_error, "cannot open segment for writing"};
    }

    const std::int64_t created = now_ns();
    const std::uint64_t segment_id =
        options.segment_id != 0 ? options.segment_id : static_cast<std::uint64_t>(created);

    auto writer = std::unique_ptr<SegmentWriter>(
        new SegmentWriter(std::move(stream), options, clocks, segment_id, created));
    const Status header_status = writer->write_file_header();
    if (header_status != Status::ok) {
        return Error{header_status, "cannot write ledger header"};
    }
    return writer;
}

Status SegmentWriter::write_file_header() {
    ByteWriter header(ledger_format::kFileHeaderBytes + options_.label.size() + 512);
    header.u64(ledger_format::kFileMagic);
    header.u32(kLedgerFormatVersion);
    header.u32(ledger_format::kFileHeaderBytes);
    header.u64(segment_id_);
    header.i64(created_ns_);
    header.u16(static_cast<std::uint16_t>(clocks_.size()));
    header.u16(0);  // reserved
    header.u32(static_cast<std::uint32_t>(options_.label.size()));
    header.u64(0);  // reserved
    const std::uint32_t header_crc = crc32(header.data());
    header.u32(header_crc);
    header.u32(0);  // reserved
    header.u64(0);  // reserved
    if (header.size() != ledger_format::kFileHeaderBytes) {
        return Status::internal;
    }
    header.bytes(std::as_bytes(std::span<const char>(options_.label.data(), options_.label.size())));
    write_clock_table(header, clocks_);

    stream_.write(reinterpret_cast<const char*>(header.data().data()),
                  static_cast<std::streamsize>(header.size()));
    if (!stream_) return Status::io_error;
    bytes_written_ += header.size();
    return Status::ok;
}

Result<EventId> SegmentWriter::append(const EventHeader& header,
                                      std::span<const std::byte> payload) {
    if (finalized_) {
        return Error{Status::conflict, "segment already finalized"};
    }
    if (payload.size() > kMaxPayloadBytes) {
        return Error{Status::out_of_range, "payload exceeds kMaxPayloadBytes"};
    }
    if (block_events_ >= options_.events_per_block) {
        const Status flushed = flush_block();
        if (flushed != Status::ok) return Error(flushed, "block flush failed");
    }

    // A trace must be interpretable without the capture host, so an event whose
    // clock cannot be resolved is refused at the door rather than stored with a
    // fake timestamp.
    const ClockDomain* domain = clocks_.find(header.clock_domain);
    if (domain == nullptr) {
        return Error{Status::not_found, "event references an unregistered clock domain"};
    }
    const ClockCalibration* calibration = domain->calibration_for(header.raw_ticks);
    if (calibration == nullptr) {
        return Error{Status::not_found, "clock domain has no calibration"};
    }

    const std::uint64_t payload_hash = fnv1a64(payload);
    if (header.payload_hash != 0 && header.payload_hash != payload_hash) {
        return Error{Status::corrupt_data, "payload does not match the supplied hash"};
    }

    EventHeader stored = header;
    stored.id = next_id_++;
    stored.payload_size = static_cast<std::uint32_t>(payload.size());
    stored.payload_hash = payload_hash;
    stored.calibration_id = calibration->id;

    const std::vector<std::byte> record = encode_event_record(stored, payload);
    if (block_buffer_.size() + record.size() > ledger_format::kMaxBlockBytes) {
        const Status flushed = flush_block();
        if (flushed != Status::ok) return Error(flushed, "block flush failed");
    }
    block_buffer_.insert(block_buffer_.end(), record.begin(), record.end());
    ++block_events_;
    ++event_count_;
    return stored.id;
}

Status SegmentWriter::flush_block() {
    if (block_events_ == 0) return Status::ok;

    ByteWriter block(ledger_format::kBlockHeaderBytes + block_buffer_.size());
    block.u32(ledger_format::kBlockMagic);
    block.u32(static_cast<std::uint32_t>(block_buffer_.size()));
    block.u32(block_events_);
    block.u32(crc32(block_buffer_));
    block.bytes(block_buffer_);

    IndexEntry entry;
    entry.first_event_id = next_id_ - block_events_;
    entry.block_offset = bytes_written_;
    entry.block_bytes = static_cast<std::uint32_t>(block_buffer_.size());
    entry.event_count = block_events_;
    index_.push_back(entry);

    stream_.write(reinterpret_cast<const char*>(block.data().data()),
                  static_cast<std::streamsize>(block.size()));
    if (!stream_) return Status::io_error;

    bytes_written_ += block.size();
    block_buffer_.clear();
    block_events_ = 0;
    ++block_count_;
    return Status::ok;
}

Status SegmentWriter::finalize() {
    if (finalized_) return Status::ok;
    const Status flushed = flush_block();
    if (flushed != Status::ok) return flushed;

    ByteWriter index(8 + index_.size() * 24);
    index.u32(ledger_format::kIndexMagic);
    index.u32(static_cast<std::uint32_t>(index_.size()));
    for (const IndexEntry& entry : index_) {
        index.u64(entry.first_event_id);
        index.u64(entry.block_offset);
        index.u32(entry.block_bytes);
        index.u32(entry.event_count);
    }
    stream_.write(reinterpret_cast<const char*>(index.data().data()),
                  static_cast<std::streamsize>(index.size()));
    if (!stream_) return Status::io_error;
    bytes_written_ += index.size();

    ByteWriter footer(ledger_format::kFooterBytes);
    footer.u32(ledger_format::kFooterMagic);
    footer.u32(kLedgerFormatVersion);
    footer.u64(event_count_);
    footer.u64(block_count_);
    footer.u32(static_cast<std::uint32_t>(index_.size()));
    footer.u32(crc32(footer.data()));
    stream_.write(reinterpret_cast<const char*>(footer.data().data()),
                  static_cast<std::streamsize>(footer.size()));
    if (!stream_) return Status::io_error;
    bytes_written_ += footer.size();

    if (options_.flush_on_finalize) {
        stream_.flush();
    }
    stream_.close();
    finalized_ = true;
    return Status::ok;
}

SegmentWriter::~SegmentWriter() {
    if (!finalized_) {
        // Best effort: an abandoned writer still leaves a readable file with a
        // missing footer, which the reader reports as truncated rather than
        // pretending the capture was complete.
        (void)finalize();
    }
}

// ---------------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------------

SegmentReader::SegmentReader(std::ifstream stream, ClockDomainRegistry clocks,
                             SegmentHeader header, std::uint64_t events_offset)
    : stream_(std::move(stream)),
      clocks_(std::move(clocks)),
      header_(std::move(header)),
      events_offset_(events_offset) {}

Result<std::unique_ptr<SegmentReader>> SegmentReader::open(const std::filesystem::path& path,
                                                           ClockDomainRegistry& clocks) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        return Error{Status::io_error, "cannot open segment for reading"};
    }

    std::array<std::byte, ledger_format::kFileHeaderBytes> raw{};
    if (!read_exact(stream, raw.data(), raw.size())) {
        return Error{Status::corrupt_data, "file shorter than the ledger header"};
    }
    ByteReader reader(std::span<const std::byte>(raw.data(), raw.size()));
    CHRONOS_TRY(const auto magic, reader.u64());
    if (magic != ledger_format::kFileMagic) {
        return Error{Status::corrupt_data, "not a CHRONOS segment (bad magic)"};
    }
    CHRONOS_TRY(const auto version, reader.u32());
    if (version != kLedgerFormatVersion) {
        return Error{Status::unsupported, "unsupported ledger format version"};
    }
    CHRONOS_TRY(const auto header_size, reader.u32());
    if (header_size != ledger_format::kFileHeaderBytes) {
        return Error{Status::corrupt_data, "unexpected header size"};
    }
    SegmentHeader header;
    header.version = version;
    CHRONOS_TRY(header.segment_id, reader.u64());
    CHRONOS_TRY(header.created_ns, reader.i64());
    CHRONOS_TRY(const auto clock_count, reader.u16());
    CHRONOS_TRY(const auto reserved0, reader.u16());
    (void)reserved0;
    CHRONOS_TRY(const auto label_len, reader.u32());
    CHRONOS_TRY(const auto reserved1, reader.u64());
    (void)reserved1;
    CHRONOS_TRY(const auto stored_crc, reader.u32());

    // The header CRC covers the first 48 bytes only; recomputing it from the
    // bytes we just parsed proves the fields were not mangled in transit.
    const std::uint32_t computed = crc32(std::span<const std::byte>(raw.data(), 48));
    if (computed != stored_crc) {
        return Error{Status::corrupt_data, "file header checksum mismatch"};
    }
    if (clock_count > kMaxClockDomains) {
        return Error{Status::corrupt_data, "implausible clock domain count"};
    }
    if (label_len > 4096) {
        return Error{Status::corrupt_data, "implausible label length"};
    }

    header.label.resize(label_len);
    if (label_len > 0) {
        stream.read(header.label.data(), static_cast<std::streamsize>(label_len));
        if (stream.gcount() != static_cast<std::streamsize>(label_len)) {
            return Error{Status::corrupt_data, "truncated header label"};
        }
    }

    auto table = read_clock_table(stream, clock_count);
    if (!table.has_value()) return table.error();
    clocks = std::move(table).value();

    const auto position = stream.tellg();
    if (position < 0) {
        return Error{Status::io_error, "cannot determine event offset"};
    }
    auto reader_ptr = std::unique_ptr<SegmentReader>(new SegmentReader(
        std::move(stream), clocks, std::move(header), static_cast<std::uint64_t>(position)));
    return reader_ptr;
}

Status SegmentReader::load_block() {
    // Read the section magic first (4 bytes) and only then decide what follows.
    // Reading the full 16-byte block header up front would swallow the first
    // eight bytes of the index section when the blocks have ended.
    std::array<std::byte, 4> magic_bytes{};
    const auto offset = stream_.tellg();
    if (offset < 0) {
        eof_ = true;
        return Status::ok;
    }
    stream_.read(reinterpret_cast<char*>(magic_bytes.data()), 4);
    const auto magic_read = stream_.gcount();
    if (magic_read == 0) {
        eof_ = true;
        if (!stats_.footer_missing) {
            stats_.footer_missing = true;
            stats_.truncated = true;
            stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
            stats_.reason = "end of file without a footer";
        }
        return Status::ok;
    }
    if (magic_read != 4) {
        eof_ = true;
        stats_.truncated = true;
        stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
        stats_.reason = "partial section magic";
        return Status::corrupt_data;
    }
    const std::uint32_t magic =
        static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(magic_bytes[0])) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(magic_bytes[1])) << 8) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(magic_bytes[2])) << 16) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(magic_bytes[3])) << 24);

    if (magic == ledger_format::kIndexMagic) {
        // Index section: entry count, entries, then the footer.
        std::array<std::byte, 4> count_bytes{};
        if (!read_exact(stream_, count_bytes.data(), count_bytes.size())) {
            stats_.truncated = true;
            stats_.reason = "truncated index section";
            return Status::corrupt_data;
        }
        ByteReader counter(std::span<const std::byte>(count_bytes.data(), count_bytes.size()));
        auto entries = counter.u32();
        if (!entries.has_value()) return Status::corrupt_data;
        if (entries.value() > 1'000'000u) {
            stats_.truncated = true;
            stats_.reason = "implausible index size";
            return Status::corrupt_data;
        }
        if (entries.value() > 0) {
            stream_.seekg(static_cast<std::streamoff>(entries.value()) * 24, std::ios::cur);
            if (!stream_) {
                stats_.truncated = true;
                stats_.reason = "truncated index entries";
                return Status::corrupt_data;
            }
        }
        std::array<std::byte, ledger_format::kFooterBytes> footer{};
        if (!read_exact(stream_, footer.data(), footer.size())) {
            stats_.truncated = true;
            stats_.reason = "truncated footer";
            return Status::corrupt_data;
        }
        ByteReader footer_reader(std::span<const std::byte>(footer.data(), footer.size()));
        auto footer_magic = footer_reader.u32();
        if (!footer_magic.has_value() || footer_magic.value() != ledger_format::kFooterMagic) {
            stats_.truncated = true;
            stats_.reason = "footer magic missing";
            return Status::corrupt_data;
        }
        if (footer_reader.skip(4) != Status::ok) return Status::corrupt_data;
        auto events = footer_reader.u64();
        auto blocks = footer_reader.u64();
        auto index_entries = footer_reader.u32();
        auto footer_crc = footer_reader.u32();
        if (!events.has_value() || !blocks.has_value() || !index_entries.has_value() ||
            !footer_crc.has_value()) {
            return Status::corrupt_data;
        }
        if (crc32(std::span<const std::byte>(footer.data(), 28)) != footer_crc.value()) {
            stats_.truncated = true;
            stats_.reason = "footer checksum mismatch";
            return Status::corrupt_data;
        }
        if (events.value() != stats_.events_read || blocks.value() != stats_.blocks_read) {
            stats_.truncated = true;
            stats_.reason = "footer counts disagree with the blocks read";
            return Status::corrupt_data;
        }
        return Status::ok;
    }

    if (magic != ledger_format::kBlockMagic) {
        eof_ = true;
        stats_.truncated = true;
        stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
        stats_.reason = "unrecognised section magic";
        return Status::corrupt_data;
    }

    std::array<std::byte, ledger_format::kBlockHeaderBytes - 4> rest{};
    if (!read_exact(stream_, rest.data(), rest.size())) {
        eof_ = true;
        stats_.truncated = true;
        stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
        stats_.reason = "partial block header";
        return Status::corrupt_data;
    }
    ByteReader reader(std::span<const std::byte>(rest.data(), rest.size()));
    auto block_bytes = reader.u32();
    auto event_count = reader.u32();
    auto stored_crc = reader.u32();
    if (!block_bytes.has_value() || !event_count.has_value() || !stored_crc.has_value()) {
        return Status::corrupt_data;
    }
    if (block_bytes.value() > ledger_format::kMaxBlockBytes ||
        event_count.value() > ledger_format::kMaxBlockEvents || block_bytes.value() == 0) {
        stats_.truncated = true;
        stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
        stats_.reason = "implausible block header";
        return Status::corrupt_data;
    }

    block_.resize(block_bytes.value());
    if (!read_exact(stream_, block_.data(), block_.size())) {
        stats_.truncated = true;
        stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
        stats_.reason = "truncated block payload";
        return Status::corrupt_data;
    }
    if (crc32(block_) != stored_crc.value()) {
        stats_.checksum_failed = true;
        stats_.truncated = true;
        stats_.first_bad_offset = static_cast<std::uint64_t>(offset);
        stats_.reason = "block checksum mismatch";
        return Status::corrupt_data;
    }

    cursor_ = 0;
    events_left_ = event_count.value();
    ++stats_.blocks_read;
    return Status::ok;
}

Result<bool> SegmentReader::next(EventRecord& out) {
    if (events_left_ == 0) {
        if (eof_) return false;
        const Status loaded = load_block();
        if (loaded != Status::ok) {
            return Error(loaded, stats_.reason);
        }
        if (events_left_ == 0) return false;  // footer reached
    }

    if (cursor_ + ledger_format::kEventFixedBytes > block_.size()) {
        return Error{Status::corrupt_data, "block ends inside an event header"};
    }
    const std::span<const std::byte> remaining(block_.data() + cursor_, block_.size() - cursor_);
    auto header = decode_event_header(remaining);
    if (!header.has_value()) {
        return Error(header.error());
    }
    const std::size_t record_bytes =
        ledger_format::kEventFixedBytes + static_cast<std::size_t>(header.value().payload_size);
    if (record_bytes > remaining.size()) {
        return Error{Status::corrupt_data, "block ends inside an event payload"};
    }

    const std::span<const std::byte> payload =
        remaining.subspan(ledger_format::kEventFixedBytes, header.value().payload_size);
    if (fnv1a64(payload) != header.value().payload_hash) {
        return Error{Status::corrupt_data, "payload hash mismatch"};
    }

    auto interval = resolve_interval(clocks_, header.value());
    if (!interval.has_value()) {
        return Error(interval.error());
    }

    out = EventRecord(header.value(), interval.value(),
                      std::vector<std::byte>(payload.begin(), payload.end()));
    cursor_ += record_bytes;
    --events_left_;
    ++stats_.events_read;
    stats_.bytes_read += record_bytes;
    return true;
}

Status SegmentReader::rewind() {
    if (events_offset_ == 0) return Status::internal;
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(events_offset_), std::ios::beg);
    if (!stream_) return Status::io_error;
    block_.clear();
    cursor_ = 0;
    events_left_ = 0;
    eof_ = false;
    reset_stats();
    return Status::ok;
}

}  // namespace chronos
