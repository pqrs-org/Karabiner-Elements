cmake_minimum_required(VERSION 3.24 FATAL_ERROR)

include (../../tests.cmake)

project (karabiner_test)

add_executable(
  karabiner_test
  src/test.cpp
)

target_link_libraries(
  karabiner_test
  libduktape
  "-framework CoreFoundation"
)

enable_pqrs_osx_autorelease_pool(karabiner_test)
