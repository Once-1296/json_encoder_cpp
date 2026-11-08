#pragma once

#include "json_encoder_cpp/export.hpp"

#include <string>

namespace json_encoder_cpp {

/// Returns a greeting for `name`.
JSON_ENCODER_CPP_EXPORT std::string greet(const std::string& name);

} // namespace json_encoder_cpp
