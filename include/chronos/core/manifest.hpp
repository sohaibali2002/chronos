// core/manifest.hpp
// ==================
//
// The run manifest: the provenance record that makes a result citable.
//
// A backtest number is worthless unless you can say which binary, which
// configuration, which data snapshot and which ordering assumptions produced
// it. The manifest is that sentence, in a format a script can diff.
//
// Format: a single header line, then `key=value` lines sorted by key, UTF-8,
// with `\` `=` and newlines escaped. Deliberately not JSON: manifests are
// written by a process that may be panicking and read by `diff`, `grep` and a
// human on call. Deliberately not binary: a manifest is small and must survive
// being copied into a ticket.
//
// The fingerprint covers every field except `fingerprint` itself, so a manifest
// can carry its own digest without circularity.

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <optional>
#include <string>
#include <string_view>

#include "chronos/core/result.hpp"

namespace chronos {

/// Ordered key/value provenance record.
class Manifest {
public:
    /// Set (or replace) a field. Keys must match `[A-Za-z0-9_.-]+`; invalid keys
    /// are ignored rather than silently escaped, because a mangled key is worse
    /// than a missing one.
    void set(std::string key, std::string value);

    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;

    /// Canonical text: `chronos-manifest 1\n` then sorted `key=value\n` lines.
    [[nodiscard]] std::string serialize() const;

    /// Parse canonical text. Unknown header lines are rejected: a manifest is a
    /// claim about provenance, so guessing at its format would be unsafe.
    [[nodiscard]] static Result<Manifest> parse(std::string_view text);

    /// FNV-1a 64 of the canonical text with the `fingerprint` field removed.
    /// Stable across platforms and runs; not a security primitive.
    [[nodiscard]] std::string fingerprint() const;

    [[nodiscard]] const std::map<std::string, std::string>& fields() const noexcept {
        return fields_;
    }

    [[nodiscard]] std::size_t size() const noexcept { return fields_.size(); }

    [[nodiscard]] Status write(const std::filesystem::path& path) const;
    [[nodiscard]] static Result<Manifest> read(const std::filesystem::path& path);

    /// `key=value` lookup with a default, for optional fields.
    [[nodiscard]] std::string get_or(std::string_view key, std::string_view fallback) const;

private:
    [[nodiscard]] static bool valid_key(std::string_view key) noexcept;
    [[nodiscard]] static std::string escape(std::string_view value);
    [[nodiscard]] static std::string unescape(std::string_view value);

    std::map<std::string, std::string> fields_{};
};

/// Version string of the library, injected by the CLI and used in manifests.
[[nodiscard]] std::string_view library_version() noexcept;

}  // namespace chronos
