add_library(svpp_ai STATIC
  src/ollama_http.cpp
  src/ollama_models.cpp
  src/ollama_generate.cpp
  src/ollama_chat.cpp
  src/chat_session.cpp
  src/intent.cpp
)
add_library(svpp::ai ALIAS svpp_ai)

target_include_directories(svpp_ai
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(svpp_ai
  PUBLIC
    svpp::base
    svpp::wavedb
  PRIVATE
    yyjson::yyjson
    fmt::fmt
)

if(WIN32)
  target_link_libraries(svpp_ai PRIVATE ws2_32)
endif()

svpp_apply_strict_cxx(svpp_ai)
