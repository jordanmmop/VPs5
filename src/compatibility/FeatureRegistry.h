#pragma once

#include <span>
#include <string_view>

namespace ps5v::compat {

enum class FeatureStatus : unsigned char {
    Implemented,   // implemented and covered by automated tests
    Experimental,  // implemented, partial validation (see `validation`)
    Absent,        // not implemented yet
    OutOfScope,    // deliberately not done (legal / ethical limits)
};
std::string_view toString(FeatureStatus status);

struct Feature {
    std::string_view area;
    std::string_view name;
    FeatureStatus status;
    std::string_view description;
    std::string_view validation;  // how it is verified (test suite, manual check, ...)
};

// Hand-maintained, honest inventory shown by the GUI "Fonctionnalites" page
// and `ps5v-cli features`. Update it together with the code and the tests.
std::span<const Feature> features();

}  // namespace ps5v::compat
