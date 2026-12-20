cmake_minimum_required(VERSION 3.24 FATAL_ERROR)

include (../../tests.cmake)

project (karabiner_test)

enable_language(OBJC)

add_executable(
  karabiner_test
  src/test.cpp
)

enable_pqrs_osx_autorelease_pool(karabiner_test)

target_link_libraries(
  karabiner_test
  pqrs_duktape
  "-framework CoreFoundation"
  "-framework CoreGraphics"
)

add_executable(
  overwrite_expected_results
  src/overwrite_expected_results.cpp
)

enable_pqrs_osx_autorelease_pool(overwrite_expected_results)

target_link_libraries(
  overwrite_expected_results
  pqrs_duktape
  "-framework CoreFoundation"
  "-framework CoreGraphics"
)
