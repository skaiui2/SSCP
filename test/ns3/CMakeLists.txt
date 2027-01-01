cmake_minimum_required(VERSION 3.21)
project(sscp_ns3_bench LANGUAGES C CXX)

find_package(ns3 3.45 EXACT CONFIG REQUIRED)

if(NOT DEFINED SSCP_DIR OR "${SSCP_DIR}" STREQUAL "")
  get_filename_component(SSCP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
endif()

set(SSCP_KCP_DIR "" CACHE PATH "Optional skywind3000/kcp source directory containing ikcp.c")
set(SSCP_NS3_HAS_KCP 0)
set(SSCP_KCP_SRC "")
if(NOT "${SSCP_KCP_DIR}" STREQUAL "" AND EXISTS "${SSCP_KCP_DIR}/ikcp.c")
  set(SSCP_NS3_HAS_KCP 1)
  set(SSCP_KCP_SRC "${SSCP_KCP_DIR}/ikcp.c")
  message(STATUS "SSCP ns-3 bench: KCP comparison enabled (${SSCP_KCP_DIR})")
else()
  message(STATUS "SSCP ns-3 bench: KCP comparison disabled (set -DSSCP_KCP_DIR=... to enable)")
endif()

add_library(sscp_ns3_transports STATIC
  transports.c
  "${SSCP_DIR}/sscp.c"
  "${SSCP_DIR}/test/common/transfer.c"
  "${SSCP_DIR}/lib/src/hashmap.c"
  "${SSCP_DIR}/lib/src/link_list.c"
  "${SSCP_DIR}/lib/src/queue.c"
  "${SSCP_DIR}/lib/src/rbtree.c"
  ${SSCP_KCP_SRC})
target_compile_features(sscp_ns3_transports PRIVATE c_std_99)
target_include_directories(sscp_ns3_transports PRIVATE
  "${SSCP_DIR}"
  "${SSCP_DIR}/lib/include"
  "${SSCP_DIR}/test/common")
if(SSCP_NS3_HAS_KCP)
  target_include_directories(sscp_ns3_transports PRIVATE "${SSCP_KCP_DIR}")
  target_compile_definitions(sscp_ns3_transports PRIVATE SSCP_NS3_HAS_KCP=1)
endif()
target_compile_definitions(sscp_ns3_transports PRIVATE
  SSCP_TICK_SCALE=1000U
  SSCP_CWND_WIN_MAX=67108864U
  SSCP_RECV_LIMIT=134217728U
  SSCP_SEND_WIN_INIT=134217728U
  SSCP_RECV_WIN_INIT=134217728U)
if(WIN32)
  target_include_directories(sscp_ns3_transports PRIVATE "${SSCP_DIR}/test/virtual/compat")
  target_link_libraries(sscp_ns3_transports PRIVATE ws2_32)
else()
  target_link_libraries(sscp_ns3_transports PRIVATE m)
endif()

add_executable(sscp_ns3_bench bench.cc)
target_compile_features(sscp_ns3_bench PRIVATE cxx_std_20)
if(SSCP_NS3_HAS_KCP)
  target_compile_definitions(sscp_ns3_bench PRIVATE SSCP_NS3_HAS_KCP=1)
endif()
target_link_libraries(sscp_ns3_bench PRIVATE
  sscp_ns3_transports
  ns3::core
  ns3::network
  ns3::internet
  ns3::point-to-point
  ns3::traffic-control)
if(WIN32)
  add_custom_command(TARGET sscp_ns3_bench POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_RUNTIME_DLLS:sscp_ns3_bench> $<TARGET_FILE_DIR:sscp_ns3_bench>
    COMMAND_EXPAND_LISTS VERBATIM)
endif()
