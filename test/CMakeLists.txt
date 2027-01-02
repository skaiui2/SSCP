cmake_minimum_required(VERSION 3.12)
project(sscp_tests C)
set(CMAKE_C_STANDARD 99)
set(SSCP_TEST_TICK_SCALE 1000 CACHE STRING "Virtual clock ticks per millisecond (1, 10, 100, or 1000)")
set(SSCP_UDP_TICK_SCALE 1000 CACHE STRING "UDP real clock ticks per millisecond (1, 10, 100, or 1000)")
if(NOT SSCP_TEST_TICK_SCALE MATCHES "^(1|10|100|1000)$")
  message(FATAL_ERROR "Set SSCP_TEST_TICK_SCALE to 1, 10, 100, or 1000")
endif()
if(NOT SSCP_UDP_TICK_SCALE MATCHES "^(1|10|100|1000)$")
  message(FATAL_ERROR "Set SSCP_UDP_TICK_SCALE to 1, 10, 100, or 1000")
endif()
option(SSCP_TEST_TRANSFER "Build generated-data transfer test" ON)
if(SSCP_TEST_TRANSFER)
  set(SSCP_DATASTRUCT
    ../lib/src/hashmap.c ../lib/src/link_list.c
    ../lib/src/queue.c ../lib/src/rbtree.c)
  set(SSCP_SIM_SRC
    sim/trace.c sim/netlink.c sim/vnet.c)
  function(sscp_test_target target)
    add_executable(${target} ${ARGN} ${SSCP_DATASTRUCT})
    if(target STREQUAL "sscp_udp")
      set(tick_scale ${SSCP_UDP_TICK_SCALE})
    else()
      set(tick_scale ${SSCP_TEST_TICK_SCALE})
    endif()
    target_compile_definitions(${target} PRIVATE SSCP_TICK_SCALE=${tick_scale}U
      SSCP_CWND_WIN_MAX=134217728U SSCP_RECV_LIMIT=268435456U
      SSCP_SEND_WIN_INIT=SSCP_RECV_LIMIT SSCP_RECV_WIN_INIT=SSCP_RECV_LIMIT)
    target_include_directories(${target} PRIVATE .. ../lib/include sim)
    if(WIN32)
      target_include_directories(${target} PRIVATE virtual/compat)
      target_link_libraries(${target} PRIVATE ws2_32)
    else()
      target_link_libraries(${target} PRIVATE m)
    endif()
  endfunction()
  sscp_test_target(sscp_virtual virtual/case_transfer.c ${SSCP_SIM_SRC} common/transfer.c)
  sscp_test_target(sscp_udp common/udp_main.c common/udp_runner.c
    common/real_clock.c common/transfer.c ../sscp.c)
  sscp_test_target(test_close virtual/case_close.c ${SSCP_SIM_SRC} common/transfer.c ../sscp.c)
  sscp_test_target(test_recovery virtual/case_recovery.c ${SSCP_SIM_SRC} common/transfer.c)
  sscp_test_target(test_handshake virtual/case_handshake.c ${SSCP_SIM_SRC} common/transfer.c ../sscp.c)
  add_executable(test_protocol virtual/case_protocol.c ${SSCP_SIM_SRC} common/transfer.c ${SSCP_DATASTRUCT})
  target_compile_definitions(test_protocol PRIVATE SSCP_TICK_SCALE=${SSCP_TEST_TICK_SCALE}U
    SSCP_CWND_WIN_MAX=262144U SSCP_RECV_LIMIT=32768U
    SSCP_SEND_WIN_INIT=32768U SSCP_RECV_WIN_INIT=32768U)
  target_include_directories(test_protocol PRIVATE .. ../lib/include sim)
  if(WIN32)
    target_include_directories(test_protocol PRIVATE virtual/compat)
    target_link_libraries(test_protocol PRIVATE ws2_32)
  else()
    target_link_libraries(test_protocol PRIVATE m)
  endif()
  add_executable(sscp_virtual_defaults virtual/case_transfer.c ${SSCP_SIM_SRC} common/transfer.c ${SSCP_DATASTRUCT})
  target_compile_definitions(sscp_virtual_defaults PRIVATE SSCP_TICK_SCALE=${SSCP_TEST_TICK_SCALE}U)
  target_include_directories(sscp_virtual_defaults PRIVATE .. ../lib/include sim)
  if(WIN32)
    target_include_directories(sscp_virtual_defaults PRIVATE virtual/compat)
    target_link_libraries(sscp_virtual_defaults PRIVATE ws2_32)
  else()
    target_link_libraries(sscp_virtual_defaults PRIVATE m)
  endif()
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_protocol PRIVATE -UNDEBUG)
  endif()
  enable_testing()
  sscp_test_target(test_lib lib.c)
  target_compile_options(test_lib PRIVATE -UNDEBUG)
  foreach(module bitmap in_cksum link_list queue hashmap rbtree)
    add_test(NAME lib_${module} COMMAND test_lib ${module})
    set_tests_properties(lib_${module} PROPERTIES LABELS lib TIMEOUT 10)
  endforeach()
  foreach(case rto_head rack_reorder rtt_sample sack_omit zero_window send_enqueue rx_overlap lifecycle_guards seq_wrap pacing_debt)
    add_test(NAME proto_${case} COMMAND test_protocol ${case})
    set_tests_properties(proto_${case} PROPERTIES LABELS "virtual;protocol" TIMEOUT 30)
  endforeach()
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  foreach(drops 1 2)
    add_test(NAME handshake_ack_loss_${drops} COMMAND test_handshake ${drops})
    set_tests_properties(handshake_ack_loss_${drops} PROPERTIES LABELS virtual TIMEOUT 30)
  endforeach()
  foreach(case_arg rescue 0rtt)
    add_test(NAME handshake_${case_arg} COMMAND test_handshake ${case_arg})
    set_tests_properties(handshake_${case_arg} PROPERTIES LABELS virtual TIMEOUT 30)
  endforeach()
    add_test(NAME udp_transfer COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:sscp_udp>
      --no-plot --bytes 8388625 --out ${CMAKE_CURRENT_BINARY_DIR}/results/udp)
    set_tests_properties(udp_transfer PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS real)
    foreach(mode prob pacing cubic prob-prob prob-aimd)
      add_test(NAME udp_${mode} COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:sscp_udp>
        --no-plot --bytes 8388625 --mode ${mode} --seconds 3
        --out ${CMAKE_CURRENT_BINARY_DIR}/results/udp-${mode})
      set_tests_properties(udp_${mode} PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS real)
    endforeach()
  add_test(NAME udp_file COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:sscp_udp>
    --file-test --bytes 8388625 --no-plot
    --out ${CMAKE_CURRENT_BINARY_DIR}/results/udp-file)
  set_tests_properties(udp_file PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS real)
  foreach(case close recovery)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
      target_compile_options(test_${case} PRIVATE -UNDEBUG)
    endif()
    add_test(NAME ${case} COMMAND test_${case})
    set_tests_properties(${case} PROPERTIES LABELS virtual)
  endforeach()
  file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/smoke
    ${CMAKE_CURRENT_BINARY_DIR}/results/loss
    ${CMAKE_CURRENT_BINARY_DIR}/results/prob
    ${CMAKE_CURRENT_BINARY_DIR}/results/cubic
    ${CMAKE_CURRENT_BINARY_DIR}/results/cubic-loss
    ${CMAKE_CURRENT_BINARY_DIR}/results/fixed-feedback
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-2
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-mixed
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-policer
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-8-loss
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-8-cubic
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-16
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-32
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-64
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-128
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-256
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-jitter
    ${CMAKE_CURRENT_BINARY_DIR}/results/jitter-exp
    ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-bw-step
    ${CMAKE_CURRENT_BINARY_DIR}/results/bw-step
    ${CMAKE_CURRENT_BINARY_DIR}/results/reorder
    ${CMAKE_CURRENT_BINARY_DIR}/results/blackout
    ${CMAKE_CURRENT_BINARY_DIR}/results/defaults
    ${CMAKE_CURRENT_BINARY_DIR}/results/replay)
  add_test(NAME transfer_smoke COMMAND sscp_virtual --bytes 8388625)
  set_tests_properties(transfer_smoke PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/smoke LABELS virtual)
  add_test(NAME transfer_loss COMMAND sscp_virtual --bytes 8388625 --loss-ppm 1000 --seed 7)
  set_tests_properties(transfer_loss PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/loss LABELS virtual)
  add_test(NAME transfer_fixed_feedback COMMAND sscp_virtual --bytes 8388625 --mbps 0 --delay-ms 50)
  set_tests_properties(transfer_fixed_feedback PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/fixed-feedback LABELS virtual)
  add_test(NAME transfer_prob COMMAND sscp_virtual --bytes 8388625 --cc 0)
  set_tests_properties(transfer_prob PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/prob LABELS virtual TIMEOUT 120)
  add_test(NAME transfer_cubic COMMAND sscp_virtual --bytes 8388625 --cc 2)
  set_tests_properties(transfer_cubic PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/cubic LABELS virtual)
  add_test(NAME transfer_cubic_loss COMMAND sscp_virtual --bytes 8388625 --cc 2 --loss-ppm 1000 --seed 7)
  set_tests_properties(transfer_cubic_loss PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/cubic-loss LABELS virtual)
  add_test(NAME transfer_mf_2 COMMAND sscp_virtual --flows 2 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 100)
  set_tests_properties(transfer_mf_2 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-2 LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_4_mixed COMMAND sscp_virtual --flows 4 --cc-list 0,0,2,2 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 100)
  set_tests_properties(transfer_mf_4_mixed PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-mixed LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_4_policer COMMAND sscp_virtual --flows 4 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --policer-burst 32768)
  set_tests_properties(transfer_mf_4_policer PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-policer LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_8_loss COMMAND sscp_virtual --flows 8 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 200 --loss-ppm 10000 --seed 7)
  set_tests_properties(transfer_mf_8_loss PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-8-loss LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_8_cubic COMMAND sscp_virtual --flows 8 --cc 2 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 200)
  set_tests_properties(transfer_mf_8_cubic PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-8-cubic LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_16 COMMAND sscp_virtual --flows 16 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 256)
  set_tests_properties(transfer_mf_16 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-16 LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_32 COMMAND sscp_virtual --flows 32 --cc 0 --seconds 3 --mbps 200 --delay-ms 25 --queue-packets 512)
  set_tests_properties(transfer_mf_32 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-32 LABELS "virtual;multiflow")
  add_test(NAME transfer_mf_64 COMMAND sscp_virtual --flows 64 --cc 0 --seconds 3 --mbps 200 --delay-ms 25 --queue-packets 512)
  set_tests_properties(transfer_mf_64 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-64 LABELS "virtual;multiflow" TIMEOUT 120)
  add_test(NAME transfer_mf_128 COMMAND sscp_virtual --flows 128 --cc 0 --seconds 3 --mbps 500 --delay-ms 25 --queue-packets 1024)
  set_tests_properties(transfer_mf_128 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-128 LABELS "virtual;multiflow" TIMEOUT 120)
  add_test(NAME transfer_mf_256 COMMAND sscp_virtual --flows 256 --cc 0 --seconds 3 --mbps 500 --delay-ms 25 --queue-packets 2048)
  set_tests_properties(transfer_mf_256 PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-256 LABELS "virtual;multiflow" TIMEOUT 180)
  add_test(NAME transfer_mf_4_jitter COMMAND sscp_virtual --flows 4 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 200 --jitter-mode uniform --jitter-ms 20 --preserve-order 0 --seed 7)
  set_tests_properties(transfer_mf_4_jitter PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-jitter LABELS "virtual;multiflow")
  add_test(NAME transfer_jitter_exp COMMAND sscp_virtual --bytes 4194304 --cc 0 --mbps 100 --delay-ms 25 --jitter-mode exp --jitter-ms 15 --preserve-order 0 --seed 7)
  set_tests_properties(transfer_jitter_exp PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/jitter-exp LABELS virtual)
  add_test(NAME transfer_mf_4_bw_step COMMAND sscp_virtual --flows 4 --cc 0 --seconds 5 --mbps 100 --delay-ms 25 --queue-packets 200 --bw-schedule 0:100,1500:20,3500:80)
  set_tests_properties(transfer_mf_4_bw_step PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/mf-4-bw-step LABELS "virtual;multiflow")
  add_test(NAME transfer_bw_step COMMAND sscp_virtual --flows 1 --cc 0 --seconds 5 --mbps 100 --delay-ms 25 --queue-packets 200 --bw-schedule 0:100,1500:20,3500:80)
  set_tests_properties(transfer_bw_step PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/bw-step LABELS virtual)
  add_test(NAME transfer_reorder COMMAND sscp_virtual --bytes 2097152 --cc 0 --mbps 100 --delay-ms 25 --reorder-ppm 200000 --reorder-delay-ms 15 --seed 7)
  set_tests_properties(transfer_reorder PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/reorder LABELS virtual)
  add_test(NAME transfer_blackout COMMAND sscp_virtual --bytes 2097152 --cc 0 --mbps 100 --delay-ms 25 --blackout-start-ms 500 --blackout-ms 1000)
  set_tests_properties(transfer_blackout PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/blackout LABELS virtual)
  add_test(NAME transfer_defaults COMMAND sscp_virtual_defaults --bytes 4194304 --cc 0 --mbps 100 --delay-ms 25 --loss-ppm 5000 --seed 7)
  set_tests_properties(transfer_defaults PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/defaults LABELS virtual)
  add_test(NAME replay_deterministic COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/virtual/check_replay.py
    $<TARGET_FILE:sscp_virtual> ${CMAKE_CURRENT_BINARY_DIR}/results/replay)
  set_tests_properties(replay_deterministic PROPERTIES LABELS virtual TIMEOUT 60)
endif()

option(SSCP_ENABLE_NS3 "Build optional ns-3.45 cross-protocol benchmark target" OFF)
if(SSCP_ENABLE_NS3)
  add_subdirectory(ns3)
endif()
