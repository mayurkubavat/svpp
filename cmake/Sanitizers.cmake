# Sanitizer instrumentation (ASan+UBSan or TSan).

if(SVPP_ENABLE_ASAN_UBSAN AND SVPP_ENABLE_TSAN)
  message(FATAL_ERROR "SVPP_ENABLE_ASAN_UBSAN and SVPP_ENABLE_TSAN are mutually exclusive.")
endif()

if(SVPP_ENABLE_ASAN_UBSAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-optimize-sibling-calls)
  add_link_options(-fsanitize=address,undefined)
endif()

if(SVPP_ENABLE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()
