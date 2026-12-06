cmake_minimum_required(VERSION 3.12)
project(sscp_relay C)
set(CMAKE_C_STANDARD 99)
set(root "${CMAKE_CURRENT_SOURCE_DIR}/..")
add_library(relay_libs STATIC
  "${root}/lib/src/hashmap.c" "${root}/lib/src/link_list.c"
  "${root}/lib/src/queue.c" "${root}/lib/src/rbtree.c")
target_include_directories(relay_libs PUBLIC "${root}" "${root}/lib/include")
if(WIN32)
  target_include_directories(relay_libs PUBLIC "${root}/test/virtual/compat")
  target_link_libraries(relay_libs PUBLIC ws2_32 advapi32 winmm)
else()
  target_link_libraries(relay_libs PUBLIC m)
endif()
add_executable(sscp-relay relay.c "${root}/test/common/real_clock.c")
target_compile_definitions(sscp-relay PRIVATE
  MTU=1280
  CWND_WIN_MAX=2097152
  RETRANS_GAP_MAX=24
  SSCP_ACK_BATCH_MAX=4U
  SSCP_ACK_DELAY_MS=8U
  SSCP_SACK_RTX_COOL_ENABLE=1
  SSCP_RTO_LOSS_RECOVER_ENABLE=1
  SSCP_RTT_BASE_EXPIRE_MS=10000U
  SSCP_CWND_MIN_SEGS=4U
  SSCP_RTO_INIT=350U
  SSCP_RTO_MAX=1000U
  SSCP_RTO_FAST_BACKOFF=1)
target_link_libraries(sscp-relay PRIVATE relay_libs)
include(CTest)
if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME relay_transfer COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_relay.py" $<TARGET_FILE:sscp-relay>)
  set_tests_properties(relay_transfer PROPERTIES TIMEOUT 90)
  add_executable(relay-pump-test test_pump.c "${root}/test/common/transfer.c" "${root}/test/virtual/vnet.c")
  target_link_libraries(relay-pump-test PRIVATE relay_libs)
  add_test(NAME relay_virtual_pump COMMAND relay-pump-test)
  add_executable(relay-obfs-test test_obfs.c)
  if(WIN32)
    target_link_libraries(relay-obfs-test PRIVATE advapi32)
  endif()
  add_test(NAME relay_obfs_crypto COMMAND relay-obfs-test)
endif()
