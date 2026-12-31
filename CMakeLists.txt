cmake_minimum_required(VERSION 3.12)
project(sscp C)

set(CMAKE_C_STANDARD 99)

option(SSCP_BUILD_EXAMPLES "Build example programs" ON)
option(SSCP_BUILD_TESTS "Build SSCP test suite" OFF)

add_library(sscp STATIC
  sscp.c
  lib/src/hashmap.c
  lib/src/link_list.c
  lib/src/queue.c
  lib/src/rbtree.c
)

target_include_directories(sscp PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/lib/include
)
target_link_libraries(sscp PUBLIC m)

if(SSCP_BUILD_EXAMPLES)
  add_executable(sscp_udp_echo examples/udp_echo.c)
  target_link_libraries(sscp_udp_echo PRIVATE sscp)
endif()

if(SSCP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()
