#include <catch2/catch_test_macros.hpp>

#include "json_encoder_cpp/json_encoder_cpp.hpp"

#include <string>

TEST_CASE("arithmetic works")
{
    CHECK(2 + 2 == 4);
}

TEST_CASE("greet names the caller")
{
    CHECK(json_encoder_cpp::greet("tests").find("tests") != std::string::npos);
}
