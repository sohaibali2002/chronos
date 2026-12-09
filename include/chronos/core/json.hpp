// core/json.hpp
// ==============
//
// A writer, not a parser.
//
// Every CHRONOS report can be emitted as JSON so that it composes with the rest
// of an operator's tooling. The framework never *reads* JSON: inputs are either
// the binary ledger or the manifest format, both of which are parsed with
// explicit, bounded code. That asymmetry is deliberate -- report output is a
// convenience, input parsing is an attack surface.
//
// The writer is small enough to keep in a header and has no dependencies. It
// produces deterministic, pretty-printed output (2-space indent, object keys in
// insertion order) so that two identical runs diff cleanly.

#pragma once

#include <cstdio>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace chronos {

/// Streaming JSON writer. Misuse (unbalanced brackets) is a bug in the caller;
/// it is not defended against at runtime.
class JsonWriter {
public:
    JsonWriter& begin_object() {
        prefix();
        out_.push_back('{');
        stack_.push_back(Frame{true, false});
        return *this;
    }

    JsonWriter& end_object() {
        if (!stack_.empty() && !stack_.back().first) newline();
        out_.push_back('}');
        if (!stack_.empty()) stack_.pop_back();
        return *this;
    }

    JsonWriter& begin_array() {
        prefix();
        out_.push_back('[');
        stack_.push_back(Frame{true, true});
        return *this;
    }

    JsonWriter& end_array() {
        if (!stack_.empty() && !stack_.back().first) newline();
        out_.push_back(']');
        if (!stack_.empty()) stack_.pop_back();
        return *this;
    }

    JsonWriter& key(std::string_view name) {
        prefix();
        escape(name);
        out_.append(": ");
        // After a key, the next value must not emit a separator of its own.
        frame_after_key_ = true;
        return *this;
    }

    JsonWriter& value(std::string_view text) {
        prefix();
        escape(text);
        return *this;
    }

    JsonWriter& value(std::uint64_t number) {
        prefix();
        out_.append(std::to_string(number));
        return *this;
    }

    JsonWriter& value(std::int64_t number) {
        prefix();
        out_.append(std::to_string(number));
        return *this;
    }

    JsonWriter& value(double number) {
        prefix();
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%.6f", number);
        out_.append(buffer);
        return *this;
    }

    JsonWriter& value(bool flag) {
        prefix();
        out_.append(flag ? "true" : "false");
        return *this;
    }

    /// Convenience: `field("events", 12u)`.
    ///
    /// Concrete overloads rather than a template: a template would instantiate
    /// for `char*` and `char[N]`, where the compiler's nonnull assumptions and
    /// string_view construction interact badly under `-Werror`. Overloads also
    /// make the set of accepted types explicit.
    JsonWriter& field(std::string_view name, std::string_view text) {
        key(name);
        return value(text);
    }
    JsonWriter& field(std::string_view name, const std::string& text) {
        return field(name, std::string_view(text));
    }
    JsonWriter& field(std::string_view name, const char* text) {
        return field(name, std::string_view(text == nullptr ? "" : text));
    }
    JsonWriter& field(std::string_view name, std::uint64_t number) {
        key(name);
        return value(number);
    }
    JsonWriter& field(std::string_view name, std::uint32_t number) {
        return field(name, static_cast<std::uint64_t>(number));
    }
    JsonWriter& field(std::string_view name, std::int64_t number) {
        key(name);
        return value(number);
    }
    JsonWriter& field(std::string_view name, std::int32_t number) {
        return field(name, static_cast<std::int64_t>(number));
    }
    JsonWriter& field(std::string_view name, double number) {
        key(name);
        return value(number);
    }
    JsonWriter& field(std::string_view name, bool flag) {
        key(name);
        return value(flag);
    }

    [[nodiscard]] const std::string& text() const noexcept { return out_; }
    [[nodiscard]] std::string take() { return std::move(out_); }

private:
    struct Frame {
        bool first{true};
        bool array{false};
    };

    void newline() {
        out_.push_back('\n');
        for (std::size_t i = 0; i < stack_.size(); ++i) out_.append("  ");
    }

    void prefix() {
        if (frame_after_key_) {
            frame_after_key_ = false;
            return;
        }
        if (stack_.empty()) return;
        Frame& frame = stack_.back();
        if (!frame.first) out_.push_back(',');
        frame.first = false;
        newline();
    }

    void escape(std::string_view text) {
        out_.push_back('"');
        for (const char c : text) {
            switch (c) {
                case '"':
                    out_.append("\\\"");
                    break;
                case '\\':
                    out_.append("\\\\");
                    break;
                case '\n':
                    out_.append("\\n");
                    break;
                case '\r':
                    out_.append("\\r");
                    break;
                case '\t':
                    out_.append("\\t");
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) {
                        char buffer[8];
                        std::snprintf(buffer, sizeof(buffer), "\\u%04x",
                                      static_cast<unsigned>(static_cast<unsigned char>(c)));
                        out_.append(buffer);
                    } else {
                        out_.push_back(c);
                    }
            }
        }
        out_.push_back('"');
    }

    std::string out_{};
    std::vector<Frame> stack_{};
    bool frame_after_key_{false};
};

}  // namespace chronos
