#pragma once
#include <stdexcept>

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct Stopped {}; // the user cancelled, or the app is closing
