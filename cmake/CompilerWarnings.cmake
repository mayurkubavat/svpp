# Strict warning, -fno-exceptions, and -fno-rtti policy for svl C++23 core targets.

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-Wno-missing-designated-field-initializers" SVPP_HAS_WNO_MISSING_DESIG_INIT)

function(svpp_apply_strict_cxx target_name)
  target_compile_features(${target_name} PUBLIC cxx_std_23)
  if(MSVC)
    target_compile_definitions(${target_name} PRIVATE
      NOMINMAX
      WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS
    )
    target_compile_options(${target_name} PRIVATE
      /EHs-c-
      /GR-
      /fp:precise
      /W4
      /permissive-
      /Zc:__cplusplus
      /utf-8
      /wd4324
      /wd4530
      /wd4577
      /wd4702
    )
    if(NOT SVPP_BUILD_TESTS AND NOT SVPP_HAS_CRAVE AND NOT SVPP_HAS_FC4SC)
      target_compile_definitions(${target_name} PRIVATE _HAS_EXCEPTIONS=0)
    endif()
    if(SVPP_ENABLE_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
    return()
  endif()
  target_compile_options(${target_name} PRIVATE
    -fno-exceptions
    -fno-rtti
    -ffp-contract=off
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
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC -O3 emits false-positive -Wnull-dereference / -Wmaybe-uninitialized inside
    # libstdc++ headers (std::vector::insert / std::variant, GCC PR 108860 / 109480 / 109561).
    target_compile_options(${target_name} PRIVATE
      -Wno-missing-field-initializers
      -Wno-null-dereference
      -Wno-maybe-uninitialized)
  elseif(SVPP_HAS_WNO_MISSING_DESIG_INIT)
    target_compile_options(${target_name} PRIVATE -Wno-missing-designated-field-initializers)
  endif()
  if(SVPP_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
endfunction()

# GoogleTest uses exceptions/RTTI internally for ASSERT/EXPECT macros; test targets
# still enforce strict compiler warnings while linking -fno-exceptions core libraries.
function(svpp_apply_test_cxx target_name)
  target_compile_features(${target_name} PRIVATE cxx_std_23)
  if(MSVC)
    target_compile_definitions(${target_name} PRIVATE
      NOMINMAX
      WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS
    )
    target_compile_options(${target_name} PRIVATE
      /EHsc
      /fp:precise
      /W4
      /permissive-
      /Zc:__cplusplus
      /utf-8
      /wd4324
    )
    if(SVPP_ENABLE_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
    return()
  endif()
  target_compile_options(${target_name} PRIVATE
    -ffp-contract=off
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnull-dereference
  )
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC -O3 emits false-positive -Wnull-dereference / -Wmaybe-uninitialized inside
    # libstdc++ headers (std::vector::insert / std::variant, GCC PR 108860 / 109480 / 109561).
    target_compile_options(${target_name} PRIVATE
      -Wno-missing-field-initializers
      -Wno-null-dereference
      -Wno-maybe-uninitialized)
  elseif(SVPP_HAS_WNO_MISSING_DESIG_INIT)
    target_compile_options(${target_name} PRIVATE -Wno-missing-designated-field-initializers)
  endif()
  if(SVPP_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
endfunction()

# Optional leaf adapter libraries (e.g. svpp_crave, svpp_fc4sc) that wrap third-party
# C++ libraries built with exceptions/RTTI. Adapters MUST catch all exceptions at
# the boundary and translate them into `svpp::Error` / `svpp::Result<T>`.
function(svpp_apply_adapter_cxx target_name)
  target_compile_features(${target_name} PUBLIC cxx_std_23)
  if(MSVC)
    target_compile_definitions(${target_name} PRIVATE
      NOMINMAX
      WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS
    )
    target_compile_options(${target_name} PRIVATE
      /EHsc
      /GR
      /bigobj
      /fp:precise
      /W4
      /permissive-
      /Zc:__cplusplus
      /utf-8
      /wd4324
      /wd4702
    )
    if(SVPP_ENABLE_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
    return()
  endif()
  target_compile_options(${target_name} PRIVATE
    -fexceptions
    -frtti
    -ffp-contract=off
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnull-dereference
    -Wimplicit-fallthrough
    -Wnon-virtual-dtor
    -Woverloaded-virtual
  )
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC -O3 emits false-positive -Wnull-dereference / -Wmaybe-uninitialized inside
    # libstdc++ headers (std::vector::insert / std::variant, GCC PR 108860 / 109480 / 109561).
    target_compile_options(${target_name} PRIVATE
      -Wno-missing-field-initializers
      -Wno-null-dereference
      -Wno-maybe-uninitialized)
  elseif(SVPP_HAS_WNO_MISSING_DESIG_INIT)
    target_compile_options(${target_name} PRIVATE -Wno-missing-designated-field-initializers)
  endif()
  if(SVPP_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
endfunction()
