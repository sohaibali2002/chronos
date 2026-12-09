// core/status.cpp -- stable spellings of the status vocabulary.

#include <string_view>

#include "chronos/core/result.hpp"

namespace chronos {

std::string_view to_string(Status status) noexcept {
    switch (status) {
        case Status::ok:
            return "ok";
        case Status::invalid_argument:
            return "invalid_argument";
        case Status::out_of_range:
            return "out_of_range";
        case Status::not_found:
            return "not_found";
        case Status::duplicate:
            return "duplicate";
        case Status::corrupt_data:
            return "corrupt_data";
        case Status::io_error:
            return "io_error";
        case Status::unsupported:
            return "unsupported";
        case Status::cycle_detected:
            return "cycle_detected";
        case Status::contract_violation:
            return "contract_violation";
        case Status::indeterminate:
            return "indeterminate";
        case Status::buffer_full:
            return "buffer_full";
        case Status::conflict:
            return "conflict";
        case Status::internal:
            return "internal";
    }
    return "internal";
}

}  // namespace chronos
