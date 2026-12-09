// event/strings.cpp -- human-facing names for event vocabulary.
//
// Reports are read by humans under time pressure, so the spellings here are
// stable API: changing one is a breaking change for log parsers and gets a
// changelog entry.

#include <string>

#include "chronos/causal/graph.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"

namespace chronos {

std::string_view to_string(EvidenceClass value) noexcept {
    switch (value) {
        case EvidenceClass::observed:
            return "observed";
        case EvidenceClass::recovered:
            return "recovered";
        case EvidenceClass::reconstructed:
            return "reconstructed";
        case EvidenceClass::inferred:
            return "inferred";
        case EvidenceClass::modelled:
            return "modelled";
    }
    return "unknown";
}

std::string_view to_string(Side side) noexcept {
    switch (side) {
        case Side::bid:
            return "bid";
        case Side::ask:
            return "ask";
        case Side::unknown:
            return "unknown";
    }
    return "unknown";
}

std::string_view to_string(CausalRelation relation) noexcept {
    switch (relation) {
        case CausalRelation::same:
            return "same";
        case CausalRelation::before:
            return "before";
        case CausalRelation::after:
            return "after";
        case CausalRelation::concurrent:
            return "concurrent";
        case CausalRelation::unknown:
            return "unknown";
    }
    return "unknown";
}

std::string quality_name(Quality quality) {
    if (quality == Quality::none) return "none";
    std::string out;
    const auto append = [&out](const char* name) {
        if (!out.empty()) out.push_back(',');
        out.append(name);
    };
    if (has_flag(quality, Quality::observed)) append("observed");
    if (has_flag(quality, Quality::recovered)) append("recovered");
    if (has_flag(quality, Quality::duplicated)) append("duplicated");
    if (has_flag(quality, Quality::gap_adjacent)) append("gap_adjacent");
    if (has_flag(quality, Quality::clock_uncertain)) append("clock_uncertain");
    if (has_flag(quality, Quality::truncated)) append("truncated");
    if (has_flag(quality, Quality::synthetic)) append("synthetic");
    if (has_flag(quality, Quality::reordered)) append("reordered");
    return out;
}

EvidenceClass evidence_class_of(const EventHeader& header) noexcept {
    // Precedence: modelled data can never be evidence of what happened, so it
    // wins over every weaker marker. Then recovered, reconstructed, inferred.
    if (has_flag(header.quality, Quality::synthetic)) return EvidenceClass::modelled;
    if (has_flag(header.quality, Quality::recovered)) return EvidenceClass::recovered;
    if (has_flag(header.quality, Quality::truncated)) return EvidenceClass::reconstructed;
    if (header.schema == SchemaId::none) return EvidenceClass::inferred;
    return EvidenceClass::observed;
}

}  // namespace chronos
