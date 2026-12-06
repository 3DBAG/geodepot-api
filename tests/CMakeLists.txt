option(GD_BUILD_INTEGRATION "Build the docker-backed integration test" ON)
if(GD_BUILD_INTEGRATION)
  add_subdirectory(integration)
endif()

# Catch2 v3: prefer a system package, fall back to CPM.
find_package(Catch2 3 QUIET)
if(NOT Catch2_FOUND)
  include(${CMAKE_SOURCE_DIR}/cmake/CPM.cmake)
  CPMAddPackage("gh:catchorg/Catch2@3.7.1")
endif()

add_executable(geodepot-unit-tests
  test_geodepot.cpp
  test_sandbox.cpp)
target_include_directories(geodepot-unit-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(geodepot-unit-tests PRIVATE
  geodepot
  Catch2::Catch2WithMain
  OpenSSL::Crypto
  nlohmann_json::nlohmann_json
  ${GEODEPOT_ARCHIVE_TARGET})
if(WIN32)
  target_compile_definitions(geodepot-unit-tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_link_libraries(geodepot-unit-tests PRIVATE ws2_32)
endif()

add_test(NAME geodepot-unit-tests COMMAND geodepot-unit-tests)
set_tests_properties(geodepot-unit-tests PROPERTIES TIMEOUT 300)
