# Sanitizer instrumentation (ASan+UBSan, TSan, or LibFuzzer+ASan+UBSan).

if(SVPP_ENABLE_ASAN_UBSAN AND SVPP_ENABLE_TSAN)
  message(FATAL_ERROR "SVPP_ENABLE_ASAN_UBSAN and SVPP_ENABLE_TSAN are mutually exclusive.")
endif()

if(SVPP_ENABLE_FUZZERS AND SVPP_ENABLE_TSAN)
  message(FATAL_ERROR "SVPP_ENABLE_FUZZERS and SVPP_ENABLE_TSAN are mutually exclusive.")
endif()

if(SVPP_ENABLE_FUZZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "SVPP_ENABLE_FUZZERS requires Clang with libFuzzer support (e.g. /opt/homebrew/opt/llvm/bin/clang++).")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -fno-optimize-sibling-calls)
  add_link_options(-fsanitize=address,undefined)
elseif(SVPP_ENABLE_ASAN_UBSAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-optimize-sibling-calls)
  add_link_options(-fsanitize=address,undefined)
endif()

if(SVPP_ENABLE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()
