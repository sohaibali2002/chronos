// core/manifest.cpp

#include "chronos/core/manifest.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "chronos/core/checksum.hpp"

namespace chronos {

namespace {

constexpr std::string_view kHeader = "chronos-manifest 1";
constexpr std::string_view kFingerprintKey = "fingerprint";

std::string serialize_body(const std::map<std::string, std::string>& fields) {
    std::string out;
    for (const auto& [key, value] : fields) {
        out.append(key);
        out.push_back('=');
        // Escape: backslash, equals, and the two characters that would break a
        // line-oriented reader. Order matters: backslash first.
        for (const char c : value) {
            switch (c) {
                case '\\':
                    out.append("\\\\");
                    break;
                case '=':
                    out.append("\\=");
                    break;
                case '\n':
                    out.append("\\n");
                    break;
                case '\r':
                    out.append("\\r");
                    break;
                default:
                    out.push_back(c);
            }
        }
        out.push_back('\n');
    }
    return out;
}

}  // namespace

std::string_view library_version() noexcept { return "0.1.0"; }

bool Manifest::valid_key(std::string_view key) noexcept {
    if (key.empty() || key.size() > 64) return false;
    for (const char c : key) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

void Manifest::set(std::string key, std::string value) {
    if (!valid_key(key)) return;
    fields_[std::move(key)] = std::move(value);
}

std::optional<std::string> Manifest::get(std::string_view key) const {
    auto it = fields_.find(std::string(key));
    if (it == fields_.end()) return std::nullopt;
    return it->second;
}

std::string Manifest::get_or(std::string_view key, std::string_view fallback) const {
    auto it = fields_.find(std::string(key));
    return it == fields_.end() ? std::string(fallback) : it->second;
}

std::string Manifest::serialize() const {
    std::string out;
    out.append(kHeader);
    out.push_back('\n');
    out.append(serialize_body(fields_));
    return out;
}

std::string Manifest::escape(std::string_view value) {
    std::string out;
    for (const char c : value) {
        if (c == '\\') out.append("\\\\");
        else if (c == '=') out.append("\\=");
        else if (c == '\n') out.append("\\n");
        else if (c == '\r') out.append("\\r");
        else out.push_back(c);
    }
    return out;
}

std::string Manifest::unescape(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\' || i + 1 >= value.size()) {
            out.push_back(value[i]);
            continue;
        }
        const char next = value[++i];
        switch (next) {
            case '\\':
                out.push_back('\\');
                break;
            case '=':
                out.push_back('=');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            default:
                out.push_back('\\');
                out.push_back(next);
        }
    }
    return out;
}

Result<Manifest> Manifest::parse(std::string_view text) {
    // Split on '\n' without allocating an istringstream per line.
    std::size_t position = 0;
    auto next_line = [&text, &position]() -> std::optional<std::string_view> {
        if (position >= text.size()) return std::nullopt;
        const std::size_t end = text.find('\n', position);
        const std::size_t stop = end == std::string_view::npos ? text.size() : end;
        const std::string_view line = text.substr(position, stop - position);
        position = stop + 1;
        return line;
    };

    auto header = next_line();
    if (!header.has_value()) {
        return Error{Status::corrupt_data, "empty manifest"};
    }
    if (*header != kHeader) {
        return Error{Status::corrupt_data, "unrecognised manifest header"};
    }

    Manifest manifest;
    while (auto line = next_line()) {
        if (line->empty()) continue;  // tolerate a trailing newline
        const std::size_t equals = line->find('=');
        if (equals == std::string_view::npos) {
            return Error{Status::corrupt_data, "manifest line without '='"};
        }
        const std::string_view key = line->substr(0, equals);
        const std::string_view value = line->substr(equals + 1);
        if (!valid_key(key)) {
            return Error{Status::corrupt_data, "invalid manifest key"};
        }
        manifest.fields_[std::string(key)] = unescape(value);
    }
    return manifest;
}

std::string Manifest::fingerprint() const {
    // The fingerprint must not include itself, so copy and remove.
    std::map<std::string, std::string> fields = fields_;
    fields.erase(std::string(kFingerprintKey));
    const std::string body = serialize_body(fields);
    const auto* raw = reinterpret_cast<const std::byte*>(body.data());
    const std::uint64_t value = fnv1a64(std::span<const std::byte>(raw, body.size()));
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(value));
    return std::string(buffer);
}

Status Manifest::write(const std::filesystem::path& path) const {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream.is_open()) return Status::io_error;
    const std::string text = serialize();
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!stream) return Status::io_error;
    return Status::ok;
}

Result<Manifest> Manifest::read(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        return Error{Status::io_error, "cannot open manifest"};
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return parse(buffer.str());
}

}  // namespace chronos
