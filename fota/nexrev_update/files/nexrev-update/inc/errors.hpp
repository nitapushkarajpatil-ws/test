#pragma once

#include <stdexcept>

namespace nexrev {

// Aborts the whole run: printed to stderr, exit status 1 (Python's SystemExit).
struct Fatal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A single component's failure; caught per component so one component failing
// doesn't prevent reporting the others' results.
struct ComponentError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

}  // namespace nexrev
