# Strict warning, -fno-exceptions, and -fno-rtti policy for svl C++23 core targets.

function(svl_apply_strict_cxx target_name)
  target_compile_features(${target_name} PUBLIC cxx_std_23)
  target_compile_options(${target_name} PRIVATE
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    -Wnon-virtual-dtor
    -Woverloaded-virtual
  )
  if(SVL_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
endfunction()

# GoogleTest uses exceptions/RTTI internally for ASSERT/EXPECT macros; test targets
# still enforce strict compiler warnings while linking -fno-exceptions core libraries.
function(svl_apply_test_cxx target_name)
  target_compile_features(${target_name} PRIVATE cxx_std_23)
  target_compile_options(${target_name} PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnull-dereference
  )
  if(SVL_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
endfunction()
