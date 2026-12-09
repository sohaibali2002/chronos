// time/clock.hpp
// ==============
//
// Clock domains, calibration provenance, and the ticks -> interval mapping.
//
// A "clock domain" is one physical counter with its own drift, offset and read
// cost: an exchange publish clock, a NIC hardware timestamp, the TSC of a
// capture box, `CLOCK_MONOTONIC` of a strategy process. Two reads from two
// domains are not comparable until a calibration relates them, and the
// calibration itself has an error bound. CHRONOS stores all three facts per
// domain so that a trace can answer "how sure are we, really, that A preceded
// B?" instead of pretending a timestamp is truth.
//
// What a calibration is
// ---------------------
// `ClockCalibration` is a linear model fitted from paired observations
// (e.g. PTP samples): at tick `anchor_ticks` the domain read `anchor_ref_ns`,
// and since then the domain has drifted by `drift_ppb` parts per billion.
// Resolving an observation is then
//
//     reference = anchor_ref + (ticks - anchor_ticks) * resolution * (1 + drift)
//
// with the multiplication done in 128 bits so that a five-year-old capture with
// microsecond ticks cannot overflow.
//
// Choosing a calibration
// ----------------------
// Calibrations are kept sorted by `anchor_ticks`. For an observation, the
// applicable calibration is the last one anchored at or before the observation's
// ticks; if the observation predates every calibration, the earliest is used
// and the resulting interval is widened by `uncalibrated_penalty_ns`. CHRONOS
// never extrapolates a drift model silently: extrapolation beyond
// `valid_for_ns` past the anchor adds the model's own uncertainty to the bound.
//
// All of this is documented at length in doc/explanation/clocks-and-ordering.md;
// the code below is the executable version of that text.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/time/interval.hpp"

namespace chronos {

/// 128-bit intermediate for tick->nanosecond arithmetic.
///
/// Declared through `__extension__` so that `-Wpedantic` accepts the GNU
/// extension rather than warning at every use. Compilers without a native
/// 128-bit integer fall back to `long double`, which keeps the code portable
/// but loses the exactness guarantee: on such a platform a tick value within
/// ~2^53 of its calibration anchor is still exact, beyond that the resolution
/// warning in doc/explanation/clocks-and-ordering.md applies.
namespace detail {
#if defined(__SIZEOF_INT128__)
__extension__ typedef __int128 WideInt;
#else
typedef long double WideInt;
#endif
}  // namespace detail

/// One linear calibration of a clock domain against the trace's reference clock.
struct ClockCalibration {
    /// Stable identity; referenced by every event so provenance survives a
    /// re-calibration mid-capture.
    std::uint32_t id{0};

    /// Tick value at which the model was anchored.
    Ticks anchor_ticks{0};

    /// Reference-time value corresponding to `anchor_ticks`.
    Nanoseconds anchor_ref_ns{0};

    /// Fractional rate error, parts per billion. Positive means the domain runs
    /// fast relative to the reference. Typical PTP-disciplined NICs: |drift| < 50.
    std::int64_t drift_ppb{0};

    /// Half-width of the calibration residual, in nanoseconds. This is the
    /// dominant term for disciplined hardware clocks (tens of nanoseconds) and a
    /// very large one for a software timestamp taken in userspace (microseconds).
    Nanoseconds uncertainty_ns{0};

    /// How long after the anchor this model is trusted before extrapolation
    /// error is added. Zero means "trust indefinitely at `uncertainty_ns`".
    Nanoseconds valid_for_ns{0};

    /// Error growth rate once `valid_for_ns` has elapsed, in ppb of elapsed
    /// time. Models temperature drift between PTP samples.
    std::int64_t extrapolation_ppb{1000};
};

/// A single raw observation from a clock domain.
struct ClockObservation {
    ClockDomainId domain{0};
    Ticks ticks{0};

    /// Extra uncertainty of *this read* (interrupt latency, cache miss on the
    /// TSC page, syscall return jitter). Added on top of the domain's floor.
    Nanoseconds read_uncertainty_ns{0};
};

/// One physical clock, its resolution floor, and its calibration history.
class ClockDomain {
public:
    ClockDomain() = default;

    ClockDomain(ClockDomainId id, std::string name, Nanoseconds resolution_ns,
                Nanoseconds base_uncertainty_ns)
        : id_(id),
          name_(std::move(name)),
          resolution_ns_(resolution_ns > 0 ? resolution_ns : 1),
          base_uncertainty_ns_(base_uncertainty_ns >= 0 ? base_uncertainty_ns : 0) {}

    [[nodiscard]] ClockDomainId id() const noexcept { return id_; }
    [[nodiscard]] const std::string& name() const noexcept { return name_; }

    /// Smallest representable tick step of the counter, in reference nanoseconds.
    [[nodiscard]] Nanoseconds resolution_ns() const noexcept { return resolution_ns_; }

    /// Unavoidable per-read error of the domain itself (before calibration).
    [[nodiscard]] Nanoseconds base_uncertainty_ns() const noexcept { return base_uncertainty_ns_; }

    /// Register a calibration. Replaces any calibration with the same `id`.
    ///
    /// Calibrations must be added in any order; the vector is kept sorted by
    /// `anchor_ticks` so lookup is a binary search.
    Status add_calibration(ClockCalibration calibration) {
        if (calibration.uncertainty_ns < 0) {
            return Status::invalid_argument;
        }
        for (auto& existing : calibrations_) {
            if (existing.id == calibration.id) {
                existing = calibration;
                sort_calibrations();
                return Status::ok;
            }
        }
        calibrations_.push_back(calibration);
        sort_calibrations();
        return Status::ok;
    }

    [[nodiscard]] const std::vector<ClockCalibration>& calibrations() const noexcept {
        return calibrations_;
    }

    /// Best calibration for a raw tick value, or nullptr when none is registered.
    ///
    /// "Best" is the latest anchor at or before `ticks`; observations before the
    /// first anchor use the earliest calibration and pay the extrapolation cost.
    [[nodiscard]] const ClockCalibration* calibration_for(Ticks ticks) const noexcept {
        if (calibrations_.empty()) return nullptr;
        // upper_bound on anchor_ticks, then step back one.
        auto it = std::upper_bound(
            calibrations_.begin(), calibrations_.end(), ticks,
            [](Ticks value, const ClockCalibration& cal) { return value < cal.anchor_ticks; });
        if (it == calibrations_.begin()) return &calibrations_.front();
        return &*(it - 1);
    }

    /// Map an observation to a reference-time interval.
    ///
    /// Returns `Status::not_found` when the domain has no calibration: an
    /// uncalibrated domain has *unknown* relation to the reference clock, and
    /// inventing one would be exactly the overclaiming this project exists to
    /// prevent. Callers that accept such data must say so (see
    /// `ReplayPolicy::allow_uncalibrated`).
    [[nodiscard]] Result<TimeInterval> observe(const ClockObservation& observation) const {
        if (observation.domain != id_) {
            return Error{Status::invalid_argument, "observation from a different clock domain"};
        }
        const ClockCalibration* cal = calibration_for(observation.ticks);
        if (cal == nullptr) {
            return Error{Status::not_found, "clock domain has no calibration"};
        }

        // Exact 128-bit arithmetic: delta ticks can be large and resolution in
        // nanoseconds multiplies it again.
        const detail::WideInt delta_ticks = static_cast<detail::WideInt>(observation.ticks) - cal->anchor_ticks;
        const detail::WideInt nominal_ns = delta_ticks * static_cast<detail::WideInt>(resolution_ns_);

        // Drift correction, rounded half away from zero.
        const detail::WideInt drift_ns = nominal_ns * static_cast<detail::WideInt>(cal->drift_ppb);
        const detail::WideInt drift_rounded = round_div(drift_ns, 1'000'000'000);

        const detail::WideInt centre = static_cast<detail::WideInt>(cal->anchor_ref_ns) + nominal_ns + drift_rounded;

        // Uncertainty: floor + calibration residual + this read, plus a model
        // penalty once the observation is past the calibration's validity window.
        detail::WideInt uncertainty = static_cast<detail::WideInt>(base_uncertainty_ns_) +
                               static_cast<detail::WideInt>(cal->uncertainty_ns) +
                               static_cast<detail::WideInt>(observation.read_uncertainty_ns > 0
                                                         ? observation.read_uncertainty_ns
                                                         : 0) +
                               static_cast<detail::WideInt>(resolution_ns_);

        const detail::WideInt elapsed = monotonic_abs(nominal_ns);
        if (cal->valid_for_ns > 0 && elapsed > static_cast<detail::WideInt>(cal->valid_for_ns)) {
            const detail::WideInt extra = (elapsed - cal->valid_for_ns) *
                                   monotonic_abs(static_cast<detail::WideInt>(cal->extrapolation_ppb)) /
                                   1'000'000'000;
            uncertainty += extra;
        }

        if (centre > static_cast<detail::WideInt>(std::numeric_limits<Nanoseconds>::max()) ||
            centre < static_cast<detail::WideInt>(std::numeric_limits<Nanoseconds>::min())) {
            return Error{Status::out_of_range, "resolved time overflows int64 nanoseconds"};
        }

        const auto centre_ns = static_cast<Nanoseconds>(centre);
        const auto bound = static_cast<Nanoseconds>(
            std::min<detail::WideInt>(uncertainty, std::numeric_limits<Nanoseconds>::max() / 4));
        return TimeInterval::from_bounds(centre_ns - bound, centre_ns + bound);
    }

    /// Convenience overload for an event that carries its own uncertainty.
    [[nodiscard]] Result<TimeInterval> observe(Ticks ticks, Nanoseconds read_uncertainty_ns = 0) const {
        return observe(ClockObservation{id_, ticks, read_uncertainty_ns});
    }

private:
    static void sort_calibrations_impl(std::vector<ClockCalibration>& v) {
        std::stable_sort(v.begin(), v.end(), [](const ClockCalibration& a, const ClockCalibration& b) {
            return a.anchor_ticks < b.anchor_ticks;
        });
    }

    void sort_calibrations() { sort_calibrations_impl(calibrations_); }

    /// Division that rounds to nearest, ties away from zero, for signed 128-bit.
    static detail::WideInt round_div(detail::WideInt numerator, detail::WideInt denominator) noexcept {
        const detail::WideInt half = denominator / 2;
        return (numerator >= 0) ? (numerator + half) / denominator
                                : -((-numerator + half) / denominator);
    }

    static detail::WideInt monotonic_abs(detail::WideInt value) noexcept {
        return value < 0 ? -value : value;
    }

    ClockDomainId id_{0};
    std::string name_{};
    Nanoseconds resolution_ns_{1};
    Nanoseconds base_uncertainty_ns_{0};
    std::vector<ClockCalibration> calibrations_{};
};

/// Owns every clock domain declared by a trace, keyed by id.
///
/// Ids are assigned by `add` and never reused, so an event referencing id 3
/// always means the same physical clock for the life of the registry -- which is
/// why the ledger persists the whole registry in its header.
class ClockDomainRegistry {
public:
    /// Create and register a domain; returns its assigned id.
    Result<ClockDomainId> add(std::string name, Nanoseconds resolution_ns,
                              Nanoseconds base_uncertainty_ns) {
        if (domains_.size() >= kMaxClockDomains) {
            return Error{Status::out_of_range, "too many clock domains"};
        }
        if (resolution_ns <= 0) {
            return Error{Status::invalid_argument, "clock resolution must be positive"};
        }
        const auto id = static_cast<ClockDomainId>(domains_.size());
        domains_.emplace_back(id, std::move(name), resolution_ns, base_uncertainty_ns);
        return id;
    }

    [[nodiscard]] const ClockDomain* find(ClockDomainId id) const noexcept {
        return id < domains_.size() ? &domains_[id] : nullptr;
    }

    [[nodiscard]] ClockDomain* find(ClockDomainId id) noexcept {
        return id < domains_.size() ? &domains_[id] : nullptr;
    }

    /// Resolve an observation using the owning domain's calibration.
    [[nodiscard]] Result<TimeInterval> interval_of(const ClockObservation& observation) const {
        const ClockDomain* domain = find(observation.domain);
        if (domain == nullptr) {
            return Error{Status::not_found, "unknown clock domain"};
        }
        return domain->observe(observation);
    }

    [[nodiscard]] std::size_t size() const noexcept { return domains_.size(); }
    [[nodiscard]] bool empty() const noexcept { return domains_.empty(); }
    [[nodiscard]] const std::vector<ClockDomain>& domains() const noexcept { return domains_; }

    /// Replace the registry wholesale (used by the ledger reader).
    void restore(std::vector<ClockDomain> domains) { domains_ = std::move(domains); }

private:
    std::vector<ClockDomain> domains_{};
};

}  // namespace chronos
