cmake_minimum_required(VERSION 3.16)
project(STTVeil_Server VERSION 0.9.0 LANGUAGES CXX)

if(POLICY CMP0167)
  cmake_policy(SET CMP0167 NEW)
endif()

option(STTVEIL_BUILD_TESTS "Build STTVeil unit tests" ON)
option(STTVEIL_BUILD_STTNET_TESTS "Build the pinned STTNet 0.7.0 regression tests" ON)
option(STTVEIL_ENABLE_SANITIZERS "Enable ASan/UBSan" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(OpenSSL 1.1.1 REQUIRED)
find_package(Threads REQUIRED)
find_package(Boost 1.75 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MARIADB REQUIRED IMPORTED_TARGET libmariadb)

add_library(jsoncpp_compat STATIC
  third_party/jsoncpp/src/json_compat.cpp)
target_include_directories(jsoncpp_compat PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/jsoncpp/include)
target_compile_features(jsoncpp_compat PUBLIC cxx_std_17)
target_include_directories(jsoncpp_compat SYSTEM PUBLIC ${Boost_INCLUDE_DIRS})
target_compile_options(jsoncpp_compat PRIVATE -Wall -Wextra -Wpedantic)

set(STTNET_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(STTNET_BUILD_TESTS ${STTVEIL_BUILD_STTNET_TESTS} CACHE BOOL "" FORCE)
set(STTNET_BUILD_BENCHMARK OFF CACHE BOOL "" FORCE)
set(STTNET_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/STTNet)

add_library(sttveil_core STATIC
  src/protocol.cpp
  src/runtime_config.cpp
  src/security.cpp
  src/state_store.cpp
  src/upload_store.cpp)
target_include_directories(sttveil_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(sttveil_core PUBLIC OpenSSL::Crypto Threads::Threads)
target_compile_options(sttveil_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sttveil_server server.cpp)
target_include_directories(sttveil_server PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/jsoncpp/include)
target_link_libraries(sttveil_server PRIVATE
  sttveil_core
  STTNet::sttnet
  PkgConfig::MARIADB
  OpenSSL::SSL
  OpenSSL::Crypto
  Threads::Threads
  dl)
target_compile_options(sttveil_server PRIVATE -Wall -Wextra -Wpedantic)

if(STTVEIL_ENABLE_SANITIZERS)
  foreach(target sttveil_core sttveil_server jsoncpp_compat)
    target_compile_options(${target} PUBLIC -fno-omit-frame-pointer -fsanitize=address,undefined)
    target_link_options(${target} PUBLIC -fsanitize=address,undefined)
  endforeach()
endif()

if(STTVEIL_BUILD_TESTS)
  enable_testing()
  add_executable(sttveil_core_tests tests/core_tests.cpp)
  target_link_libraries(sttveil_core_tests PRIVATE sttveil_core)
  add_test(NAME sttveil_core_tests COMMAND sttveil_core_tests)

  add_executable(jsoncpp_compat_tests tests/jsoncpp_compat_tests.cpp)
  target_link_libraries(jsoncpp_compat_tests PRIVATE jsoncpp_compat)
  add_test(NAME jsoncpp_compat_tests COMMAND jsoncpp_compat_tests)

  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME group_lifecycle_static_check
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/group_lifecycle_static_check.py)
    add_test(NAME reliability_security_static_check
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/reliability_security_static_check.py)
    add_test(NAME v090_security_static_check
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/v090_security_static_check.py)
  endif()
endif()
