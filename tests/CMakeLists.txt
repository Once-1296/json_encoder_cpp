# Unit tests (catch2). Run: ctest --preset debug
add_executable(json_encoder_cpp-tests test_main.cpp)
target_link_libraries(json_encoder_cpp-tests PRIVATE ${LILIM_TEST_DEPENDENCIES} json_encoder_cpp::json_encoder_cpp)
lilim_set_warnings(json_encoder_cpp-tests)
add_test(NAME json_encoder_cpp-tests COMMAND json_encoder_cpp-tests)
