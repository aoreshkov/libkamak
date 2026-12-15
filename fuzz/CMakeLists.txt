# SPDX-License-Identifier: Apache-2.0
# Fuzz targets. With KAMAK_FUZZ_ENGINE=libfuzzer (Clang) they are real libFuzzer
# binaries. With external, the build environment sets the compiler flags and links the
# engine through KAMAK_FUZZ_LINK_FLAGS, as OSS-Fuzz does (fuzz/oss-fuzz/build.sh); the
# targets are linked by the C++ compiler, because an engine may be a C++ library.
# Otherwise they link a replay driver and run over the seed corpus in CTest.

set(KAMAK_FUZZ_TARGETS fuzz_json fuzz_text fuzz_server fuzz_uritemplate fuzz_http
  fuzz_sse fuzz_client fuzz_oauth fuzz_stdio fuzz_http_agent fuzz_json_partial fuzz_schema)

file(GLOB _spec_examples "${PROJECT_SOURCE_DIR}/spec/2026-07-28/examples/*/*.json")
file(GLOB _json_seeds "${CMAKE_CURRENT_SOURCE_DIR}/corpus/json/*")
file(GLOB _text_seeds "${CMAKE_CURRENT_SOURCE_DIR}/corpus/text/*")
set(fuzz_json_SEEDS ${_json_seeds} ${_spec_examples})
set(fuzz_text_SEEDS ${_text_seeds} ${_json_seeds})
file(GLOB fuzz_server_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/server/*")
file(GLOB fuzz_uritemplate_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/uritemplate/*")
file(GLOB fuzz_http_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/http/*")
file(GLOB fuzz_sse_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/sse/*")
file(GLOB fuzz_http_agent_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/http_agent/*")
file(GLOB fuzz_json_partial_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/json_partial/*")
file(GLOB fuzz_schema_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/schema/*")
file(GLOB fuzz_client_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/client/*")
file(GLOB fuzz_oauth_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/oauth/*")
file(GLOB fuzz_stdio_SEEDS "${CMAKE_CURRENT_SOURCE_DIR}/corpus/stdio/*")

if(KAMAK_FUZZ_ENGINE STREQUAL "external")
  if(NOT KAMAK_FUZZ_LINK_FLAGS)
    message(FATAL_ERROR "KAMAK_FUZZ_ENGINE=external needs KAMAK_FUZZ_LINK_FLAGS")
  endif()
  enable_language(CXX)
  separate_arguments(_fuzz_link_flags UNIX_COMMAND "${KAMAK_FUZZ_LINK_FLAGS}")
endif()

# fuzz_schema compares kamak_schema with the test-only validator, tests/support/schema_check.c,
# which parses with a yyjson of its own (external linkage; libkamak's copy is internal).
if(KAMAK_USE_SYSTEM_YYJSON)
  add_library(kamak_fuzz_yyjson INTERFACE)
  target_link_libraries(kamak_fuzz_yyjson INTERFACE yyjson::yyjson)
else()
  add_library(kamak_fuzz_yyjson STATIC "${PROJECT_SOURCE_DIR}/third_party/yyjson/yyjson.c")
  target_include_directories(kamak_fuzz_yyjson SYSTEM PUBLIC "${PROJECT_SOURCE_DIR}/third_party/yyjson")
  target_compile_definitions(kamak_fuzz_yyjson PUBLIC YYJSON_DISABLE_NON_STANDARD=1)
endif()
set(fuzz_schema_EXTRA_SOURCES "${PROJECT_SOURCE_DIR}/tests/support/schema_check.c")

foreach(t IN LISTS KAMAK_FUZZ_TARGETS)
  if(KAMAK_FUZZ_ENGINE STREQUAL "libfuzzer")
    add_executable(${t} ${t}.c ${${t}_EXTRA_SOURCES})
    target_link_options(${t} PRIVATE -fsanitize=fuzzer)
  elseif(KAMAK_FUZZ_ENGINE STREQUAL "external")
    add_executable(${t} ${t}.c ${${t}_EXTRA_SOURCES})
    target_link_options(${t} PRIVATE ${_fuzz_link_flags})
    set_target_properties(${t} PROPERTIES LINKER_LANGUAGE CXX)
  else()
    add_executable(${t} ${t}.c ${${t}_EXTRA_SOURCES} standalone_main.c)
  endif()
  target_link_libraries(${t} PRIVATE kamak_testlib)
  if(${t}_EXTRA_SOURCES)
    target_link_libraries(${t} PRIVATE kamak_fuzz_yyjson)
    target_include_directories(${t} PRIVATE "${PROJECT_SOURCE_DIR}/tests/support")
    if(KAMAK_HAVE_LIBM)
      target_link_libraries(${t} PRIVATE m)
    endif()
  endif()
  target_include_directories(${t} PRIVATE "${PROJECT_SOURCE_DIR}/src/core"
    "${PROJECT_SOURCE_DIR}/src/transport" "${PROJECT_SOURCE_DIR}/src/protocol"
    "${PROJECT_SOURCE_DIR}/src/client" "${PROJECT_SOURCE_DIR}/src/jsonrpc")
  kamak_target_warnings(${t})
  if(MSVC)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  if(KAMAK_FUZZ_ENGINE STREQUAL "libfuzzer")
    add_test(NAME ${t}_seeds COMMAND ${t} -runs=0 ${${t}_SEEDS})
  elseif(KAMAK_FUZZ_ENGINE STREQUAL "external")
    # The engine may not take libFuzzer's flags; build.sh packs the seeds instead.
  else()
    add_test(NAME ${t}_seeds COMMAND ${t} ${${t}_SEEDS})
  endif()
endforeach()

if(KAMAK_FUZZ_ENGINE STREQUAL "standalone")
  # The replay driver must fail on an input it cannot read (here a directory),
  # not replay it as empty.
  add_test(NAME fuzz_replay_unreadable COMMAND fuzz_json "${CMAKE_CURRENT_SOURCE_DIR}/corpus")
  set_tests_properties(fuzz_replay_unreadable PROPERTIES
    PASS_REGULAR_EXPRESSION "cannot (read|open) ")
endif()
