set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum OS X deployment version")

set(CMAKE_CXX_STANDARD 23)

include_directories(SYSTEM ${CMAKE_CURRENT_LIST_DIR}/../vendor/vendor/include)
include_directories(${CMAKE_CURRENT_LIST_DIR}/../src/share)

add_compile_options(-Wall)
add_compile_options(-Werror)
add_compile_options(-O2)

add_compile_options(-fsanitize=address)
add_link_options(-fsanitize=address)

function(enable_pqrs_osx_autorelease_pool target)
  set(autorelease_pool_impl
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../vendor/vendor/src/pqrs/osx/autorelease_pool/PQRSOSXAutoreleasePoolImpl.m
  )

  set_source_files_properties(
    ${autorelease_pool_impl}
    PROPERTIES
    COMPILE_OPTIONS -fno-objc-arc
  )

  target_sources(
    ${target}
    PRIVATE
    ${autorelease_pool_impl}
  )

  target_link_libraries(
    ${target}
    "-framework Foundation"
  )
endfunction()

#
# duktape
#

add_library(pqrs_duktape STATIC
  ${CMAKE_CURRENT_LIST_DIR}/../vendor/vendor/src/duktape_wrapper.c
  ${CMAKE_CURRENT_LIST_DIR}/../vendor/vendor/src/console_wrapper.c
  ${CMAKE_CURRENT_LIST_DIR}/../vendor/vendor/src/module_node_wrapper.c
)
