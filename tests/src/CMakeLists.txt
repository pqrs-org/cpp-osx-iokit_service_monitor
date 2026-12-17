cmake_minimum_required(VERSION 3.24 FATAL_ERROR)

set(CMAKE_CXX_STANDARD 23)

add_compile_options(-Wall)
add_compile_options(-Werror)
add_compile_options(-O2)

add_compile_options(-fsanitize=address)
add_link_options(-fsanitize=address)

include_directories(${CMAKE_CURRENT_LIST_DIR}/../../include)
include_directories(SYSTEM ${CMAKE_CURRENT_LIST_DIR}/../../vendor/vendor/include)

project (test LANGUAGES C CXX OBJC)

set(AUTORELEASE_POOL_IMPL
  ${CMAKE_CURRENT_LIST_DIR}/../../vendor/vendor/src/pqrs/osx/autorelease_pool/PQRSOSXAutoreleasePoolImpl.m
)
set_source_files_properties(${AUTORELEASE_POOL_IMPL} PROPERTIES COMPILE_OPTIONS -fno-objc-arc)

add_executable(
  test
  test.cpp
  ${AUTORELEASE_POOL_IMPL}
)

target_link_libraries(
  test
  "-framework CoreFoundation"
  "-framework Foundation"
  "-framework IOKit"
)

add_executable(lifetime_test lifetime_test.cpp ${AUTORELEASE_POOL_IMPL})
target_link_libraries(lifetime_test "-framework CoreFoundation" "-framework Foundation" "-framework IOKit")
