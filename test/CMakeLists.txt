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

  function(sscp_base_target target tick_scale)
    add_executable(${target} ${ARGN} ${SSCP_DATASTRUCT})
    target_compile_definitions(${target} PRIVATE SSCP_TICK_SCALE=${tick_scale}U)
    target_include_directories(${target} PRIVATE .. ../lib/include sim)
    if(WIN32)
      target_include_directories(${target} PRIVATE virtual/compat)
      target_link_libraries(${target} PRIVATE ws2_32)
    else()
      target_link_libraries(${target} PRIVATE m)
    endif()
  endfunction()

  function(sscp_test_target target)
    if(target STREQUAL "sscp_udp")
      set(tick_scale ${SSCP_UDP_TICK_SCALE})
    else()
      set(tick_scale ${SSCP_TEST_TICK_SCALE})
    endif()
    sscp_base_target(${target} ${tick_scale} ${ARGN})
    target_compile_definitions(${target} PRIVATE
      SSCP_CWND_WIN_MAX=134217728U SSCP_RECV_LIMIT=268435456U
      SSCP_SEND_WIN_INIT=SSCP_RECV_LIMIT SSCP_RECV_WIN_INIT=SSCP_RECV_LIMIT)
  endfunction()

  sscp_test_target(sscp_virtual virtual/case_transfer.c ${SSCP_SIM_SRC} common/transfer.c)
  sscp_test_target(sscp_udp common/udp_main.c common/udp_runner.c
    common/real_clock.c common/transfer.c ../sscp.c)
  sscp_test_target(test_close virtual/case_close.c ${SSCP_SIM_SRC} ../sscp.c)
  sscp_test_target(test_recovery virtual/case_recovery.c ${SSCP_SIM_SRC} common/transfer.c)
  sscp_test_target(test_handshake virtual/case_handshake.c ${SSCP_SIM_SRC} common/transfer.c ../sscp.c)
  sscp_base_target(test_protocol ${SSCP_TEST_TICK_SCALE} virtual/case_protocol.c ${SSCP_SIM_SRC})
  target_compile_definitions(test_protocol PRIVATE
    SSCP_CWND_WIN_MAX=262144U SSCP_RECV_LIMIT=32768U
    SSCP_SEND_WIN_INIT=32768U SSCP_RECV_WIN_INIT=32768U)
  sscp_base_target(sscp_virtual_defaults ${SSCP_TEST_TICK_SCALE}
    virtual/case_transfer.c ${SSCP_SIM_SRC} common/transfer.c)
  sscp_test_target(test_lib lib.c)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    foreach(t test_protocol test_lib test_close test_recovery)
      target_compile_options(${t} PRIVATE -UNDEBUG)
    endforeach()
  endif()

  enable_testing()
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
    --bytes 8388625 --out ${CMAKE_CURRENT_BINARY_DIR}/results/udp)
  set_tests_properties(udp_transfer PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS real)
  foreach(mode prob cubic prob-prob prob-aimd)
    add_test(NAME udp_${mode} COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:sscp_udp>
      --bytes 8388625 --mode ${mode} --seconds 3
      --out ${CMAKE_CURRENT_BINARY_DIR}/results/udp-${mode})
    set_tests_properties(udp_${mode} PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS real)
  endforeach()
  add_test(NAME udp_file COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/run.py $<TARGET_FILE:sscp_udp>
    --file-test --bytes 8388625
    --out ${CMAKE_CURRENT_BINARY_DIR}/results/udp-file)
  set_tests_properties(udp_file PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS real)

  foreach(case close recovery)
    add_test(NAME ${case} COMMAND test_${case})
    set_tests_properties(${case} PROPERTIES LABELS virtual)
  endforeach()

  function(sscp_virtual_test name dir labels timeout)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/${dir})
    add_test(NAME ${name} COMMAND ${ARGN})
    set_tests_properties(${name} PROPERTIES
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/results/${dir}
      LABELS "${labels}")
    if(timeout GREATER 0)
      set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout})
    endif()
  endfunction()

  sscp_virtual_test(transfer_smoke smoke virtual 0 sscp_virtual --bytes 8388625)
  sscp_virtual_test(transfer_loss loss virtual 0 sscp_virtual --bytes 8388625 --loss-ppm 1000 --seed 7)
  sscp_virtual_test(transfer_fixed_feedback fixed-feedback virtual 0 sscp_virtual --bytes 8388625 --mbps 0 --delay-ms 50)
  sscp_virtual_test(transfer_prob prob virtual 120 sscp_virtual --bytes 8388625 --cc 0)
  sscp_virtual_test(transfer_cubic cubic virtual 0 sscp_virtual --bytes 8388625 --cc 2)
  sscp_virtual_test(transfer_cubic_loss cubic-loss virtual 0 sscp_virtual --bytes 8388625 --cc 2 --loss-ppm 1000 --seed 7)
  sscp_virtual_test(transfer_mf_2 mf-2 "virtual;multiflow" 0 sscp_virtual --flows 2 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 100)
  sscp_virtual_test(transfer_mf_4_mixed mf-4-mixed "virtual;multiflow" 0 sscp_virtual --flows 4 --cc-list 0,0,2,2 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 100)
  sscp_virtual_test(transfer_mf_4_policer mf-4-policer "virtual;multiflow" 0 sscp_virtual --flows 4 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --policer-burst 32768)
  sscp_virtual_test(transfer_mf_8_loss mf-8-loss "virtual;multiflow" 0 sscp_virtual --flows 8 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 200 --loss-ppm 10000 --seed 7)
  sscp_virtual_test(transfer_mf_8_cubic mf-8-cubic "virtual;multiflow" 0 sscp_virtual --flows 8 --cc 2 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 200)
  sscp_virtual_test(transfer_mf_16 mf-16 "virtual;multiflow" 0 sscp_virtual --flows 16 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 256)
  sscp_virtual_test(transfer_mf_32 mf-32 "virtual;multiflow" 0 sscp_virtual --flows 32 --cc 0 --seconds 3 --mbps 200 --delay-ms 25 --queue-packets 512)
  sscp_virtual_test(transfer_mf_64 mf-64 "virtual;multiflow" 120 sscp_virtual --flows 64 --cc 0 --seconds 3 --mbps 200 --delay-ms 25 --queue-packets 512)
  sscp_virtual_test(transfer_mf_128 mf-128 "virtual;multiflow" 120 sscp_virtual --flows 128 --cc 0 --seconds 3 --mbps 500 --delay-ms 25 --queue-packets 1024)
  sscp_virtual_test(transfer_mf_256 mf-256 "virtual;multiflow" 180 sscp_virtual --flows 256 --cc 0 --seconds 3 --mbps 500 --delay-ms 25 --queue-packets 2048)
  sscp_virtual_test(transfer_mf_4_jitter mf-4-jitter "virtual;multiflow" 0 sscp_virtual --flows 4 --cc 0 --seconds 3 --mbps 100 --delay-ms 25 --queue-packets 200 --jitter-mode uniform --jitter-ms 20 --preserve-order 0 --seed 7)
  sscp_virtual_test(transfer_jitter_exp jitter-exp virtual 0 sscp_virtual --bytes 4194304 --cc 0 --mbps 100 --delay-ms 25 --jitter-mode exp --jitter-ms 15 --preserve-order 0 --seed 7)
  sscp_virtual_test(transfer_mf_4_bw_step mf-4-bw-step "virtual;multiflow" 0 sscp_virtual --flows 4 --cc 0 --seconds 5 --mbps 100 --delay-ms 25 --queue-packets 200 --bw-schedule 0:100,1500:20,3500:80)
  sscp_virtual_test(transfer_bw_step bw-step virtual 0 sscp_virtual --flows 1 --cc 0 --seconds 5 --mbps 100 --delay-ms 25 --queue-packets 200 --bw-schedule 0:100,1500:20,3500:80)
  sscp_virtual_test(transfer_reorder reorder virtual 0 sscp_virtual --bytes 2097152 --cc 0 --mbps 100 --delay-ms 25 --reorder-ppm 200000 --reorder-delay-ms 15 --seed 7)
  sscp_virtual_test(transfer_blackout blackout virtual 0 sscp_virtual --bytes 2097152 --cc 0 --mbps 100 --delay-ms 25 --blackout-start-ms 500 --blackout-ms 1000)
  sscp_virtual_test(transfer_defaults defaults virtual 0 sscp_virtual_defaults --bytes 4194304 --cc 0 --mbps 100 --delay-ms 25 --loss-ppm 5000 --seed 7)
endif()

option(SSCP_ENABLE_NS3 "Build optional ns-3.45 cross-protocol benchmark target" OFF)
if(SSCP_ENABLE_NS3)
  add_subdirectory(ns3)
endif()
