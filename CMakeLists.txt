# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
cmake_minimum_required(VERSION 3.20)
project(verbs3 VERSION 0.4.1 LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -g1")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # For scripts/lint.sh.

# For all code of this project. -Wnull-dereference is not here, because GCC 13 finds something in its own library.
set(WARNINGS -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wold-style-cast -Wcast-qual -Wshadow -Wformat=2
  -Wimplicit-fallthrough)

find_package(Threads REQUIRED)
if(STATIC_DEPS) # A directory with static builds of libcurl and OpenSSL, see packaging/.
  add_library(deps INTERFACE)
  target_include_directories(deps INTERFACE ${STATIC_DEPS}/include)
  target_compile_definitions(deps INTERFACE CURL_STATICLIB)
  target_link_libraries(deps INTERFACE ${STATIC_DEPS}/lib/libcurl.a ${STATIC_DEPS}/lib/libssl.a
    ${STATIC_DEPS}/lib/libcrypto.a -static-libstdc++ -static-libgcc)
else()
  find_package(CURL REQUIRED)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  add_library(deps INTERFACE)
  target_link_libraries(deps INTERFACE CURL::libcurl OpenSSL::Crypto)
endif()
# Only the headers. The libraries are loaded at run time, see src/verbs_loader.cc.
find_path(VERBS_INCLUDE infiniband/mlx5dv.h REQUIRED)

add_library(core STATIC
  src/answer.cc
  src/arrival.cc
  src/bench.cc
  src/bench_cleanup.cc
  src/bench_report.cc
  src/bench_source.cc
  src/buffer.cc
  src/cancel.cc
  src/check.cc
  src/check_object.cc
  src/check_report.cc
  src/control_request.cc
  src/counters.cc
  src/cp.cc
  src/cpu_usage.cc
  src/download.cc
  src/endpoint.cc
  src/engine.cc
  src/file.cc
  src/file_upload.cc
  src/io_pool.cc
  src/latency_histogram.cc
  src/listing.cc
  src/local_files.cc
  src/memory_limits.cc
  src/multipart.cc
  src/nic.cc
  src/numa.cc
  src/options.cc
  src/path_check.cc
  src/plan.cc
  src/progress.cc
  src/protocol.cc
  src/range.cc
  src/rdma.cc
  src/rdma_device.cc
  src/request_log.cc
  src/response_parser.cc
  src/route.cc
  src/run_state.cc
  src/run_stats.cc
  src/s3_config.cc
  src/s3_connection.cc
  src/s3_message.cc
  src/s3_operations.cc
  src/s3_url.cc
  src/scratch.cc
  src/session.cc
  src/signing.cc
  src/slot_buffer.cc
  src/sync.cc
  src/transfer.cc
  src/upload.cc
  src/util.cc
  src/verbs_loader.cc
  src/wire_request.cc
  src/worker.cc
  src/xml.cc)
target_compile_options(core PRIVATE ${WARNINGS})
target_include_directories(core PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_include_directories(core SYSTEM PUBLIC ${VERBS_INCLUDE})
target_link_libraries(core PUBLIC deps Threads::Threads ${CMAKE_DL_LIBS})

add_executable(verbs3 src/main.cc)
target_compile_options(verbs3 PRIVATE ${WARNINGS})
target_compile_definitions(verbs3 PRIVATE VERBS3_VERSION="${PROJECT_VERSION}")
target_link_libraries(verbs3 PRIVATE core)
install(TARGETS verbs3 RUNTIME DESTINATION bin)

enable_testing()

# Every header must compile alone. The second list is what the command line and the planning are made of. It has to do
# without libcurl, so that those can be tested, and read, without the network.
file(GLOB HEADERS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.h)
set(HEADERS_WITHOUT_CURL bench buffer check counters cp cpu_usage endpoint file listing local_files memory_limits nic numa options
  path_check plan protocol rdma route run_stats s3_config s3_url session signing sync util xml)
foreach(name ${HEADERS_WITHOUT_CURL})
  if(NOT EXISTS ${CMAKE_SOURCE_DIR}/src/${name}.h)
    message(FATAL_ERROR "HEADERS_WITHOUT_CURL names ${name}, but there is no src/${name}.h.")
  endif()
endforeach()
set(HEADER_CHECKS)
foreach(header ${HEADERS})
  get_filename_component(name ${header} NAME_WE)
  set(check "#include \"${name}.h\"\n#include \"${name}.h\"  // must not matter\n")
  if(name IN_LIST HEADERS_WITHOUT_CURL)
    string(APPEND check "#ifdef LIBCURL_VERSION_NUM\n#error \"${name}.h includes libcurl\"\n#endif\n")
  endif()
  file(CONFIGURE OUTPUT header_checks/${name}.cc CONTENT "${check}" @ONLY)
  list(APPEND HEADER_CHECKS ${CMAKE_BINARY_DIR}/header_checks/${name}.cc)
endforeach()
add_library(header_checks OBJECT ${HEADER_CHECKS})
target_compile_options(header_checks PRIVATE ${WARNINGS})
target_link_libraries(header_checks PRIVATE core)

add_library(hardware_tests STATIC EXCLUDE_FROM_ALL tests/hardware/faults.cc tests/hardware/hardware_tests.cc
  tests/hardware/owned_objects.cc tests/hardware/revoked.cc tests/hardware/soak.cc)
target_compile_options(hardware_tests PRIVATE ${WARNINGS})
target_include_directories(hardware_tests PUBLIC ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(hardware_tests PUBLIC core)
foreach(t revoked faults soak) # These need an object store and an RDMA NIC.
  add_executable(${t}_test EXCLUDE_FROM_ALL tests/hardware/${t}_main.cc)
  target_compile_options(${t}_test PRIVATE ${WARNINGS})
  target_link_libraries(${t}_test PRIVATE hardware_tests)
endforeach()

# Offline tests with a fake store and a fake NIC.
add_library(test_support STATIC tests/support/fake_home.cc tests/support/fake_nic.cc tests/support/fake_store.cc
  tests/support/fake_system.cc tests/support/locked_memory.cc tests/support/privileges.cc
  tests/support/temporary_directory.cc tests/support/testing.cc tests/support/testing_main.cc)
target_compile_options(test_support PRIVATE ${WARNINGS})
target_include_directories(test_support PUBLIC ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_support PUBLIC core)
set(TESTS
  arrival_test
  bench_test
  cancel_test
  check_test
  counters_test
  cpu_usage_test
  engine_failure_test
  engine_lifecycle_test
  engine_test
  file_failure_test
  file_upload_test
  hardware_model_test
  local_files_test
  memory_limits_test
  options_test
  plan_test
  progress_test
  protocol_test
  range_test
  rdma_commands_test
  rdma_test
  request_log_test
  route_test
  s3_config_test
  s3_test
  signing_test
  slot_time_test
  util_test
  xml_test)
# No test can be forgotten here, and none can get lost unnoticed.
file(GLOB TEST_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/*_test.cc)
list(TRANSFORM TEST_FILES REPLACE "^.*/([^/]+)\\.cc$" "\\1")
if(NOT TESTS STREQUAL TEST_FILES)
  message(FATAL_ERROR "The list of tests isn't what is in tests/:\n  ${TESTS}\n  ${TEST_FILES}")
endif()
if(STATIC_DEPS)
  # These replace functions at link time. A static libcurl uses some of them itself, and the old glibc of the container
  # that builds the release has other names for some. They run in every other build.
  list(FILTER TESTS EXCLUDE REGEX "_failure_test")
endif()
foreach(t ${TESTS})
  add_executable(${t} tests/${t}.cc)
  target_compile_options(${t} PRIVATE ${WARNINGS})
  target_link_libraries(${t} PRIVATE hardware_tests test_support)
  add_test(NAME ${t} COMMAND ${t})
  # 77 is kSkippedExitCode of tests/support/testing.h.
  set_tests_properties(${t} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
endforeach()

# Stand-ins for the two RDMA libraries. They have the same file names, and rdma_test finds them first.
add_library(fake_ibverbs SHARED tests/support/fake_ibverbs.cc)
add_library(fake_mlx5 SHARED tests/support/fake_mlx5.cc)
set_target_properties(fake_ibverbs PROPERTIES OUTPUT_NAME ibverbs)
set_target_properties(fake_mlx5 PROPERTIES OUTPUT_NAME mlx5)
foreach(library fake_ibverbs fake_mlx5)
  set_target_properties(${library} PROPERTIES SOVERSION 1 LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fake_libraries)
  target_compile_options(${library} PRIVATE ${WARNINGS})
  target_include_directories(${library} PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/tests)
  target_include_directories(${library} SYSTEM PRIVATE ${VERBS_INCLUDE})
endforeach()
target_link_libraries(fake_mlx5 PRIVATE fake_ibverbs)
target_link_libraries(rdma_test PRIVATE fake_mlx5 fake_ibverbs)

# They measure short times.
set_tests_properties(cancel_test engine_lifecycle_test rdma_commands_test route_test slot_time_test
                     PROPERTIES RUN_SERIAL ON)

# It has its own versions of some functions of the program, for example to open fake NICs. They come first and win.
target_link_options(rdma_commands_test PRIVATE LINKER:--allow-multiple-definition)

if(NOT STATIC_DEPS)
  # Lets calls to the system and to libcurl fail, see tests/support/failures.h.
  target_sources(engine_failure_test PRIVATE tests/support/failures.cc)
  foreach(f mmap munmap curl_multi_init curl_multi_cleanup curl_easy_init curl_easy_cleanup curl_easy_setopt
    curl_slist_append curl_multi_add_handle curl_multi_remove_handle curl_multi_perform curl_multi_poll
    curl_multi_wakeup
    # Starts a std::thread.
    _ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE)
    target_link_options(engine_failure_test PRIVATE LINKER:--wrap=${f})
  endforeach()
  set_tests_properties(engine_failure_test PROPERTIES TIMEOUT 300)
  target_sources(file_failure_test PRIVATE tests/support/file_failures.cc)
  foreach(f openat fcntl fstat fallocate pread pwrite ftruncate fsync rename close closedir)
    target_link_options(file_failure_test PRIVATE LINKER:--wrap=${f})
  endforeach()

  # The real program against a fake store. One test for each file, so that they can run at the same time. The container
  # that builds the release has no Python.
  set(Python3_FIND_UNVERSIONED_NAMES FIRST) # The python3 for which the system installs botocore.
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  # run.py has the list of what has to be there, and checks it.
  file(GLOB CLI_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/cli/test_*.py)
  foreach(source ${CLI_TESTS})
    get_filename_component(t ${source} NAME_WE)
    add_test(NAME cli_${t} COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/tests/cli/run.py ${t})
    set_tests_properties(cli_${t} PROPERTIES TIMEOUT 300
                         ENVIRONMENT "VERBS3=$<TARGET_FILE:verbs3>;PYTHONDONTWRITEBYTECODE=1")
  endforeach()
endif()
