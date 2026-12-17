cmake_minimum_required(VERSION 3.26)
set(CMAKE_OSX_DEPLOYMENT_TARGET 13.0 CACHE STRING "The oldest macOS to run on")
project(usdpack VERSION 0.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The SDK that deps/ builds. Point CMAKE_PREFIX_PATH elsewhere to use another OpenUSD.
list(APPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/build/sdk")
find_package(pxr CONFIG REQUIRED)

include(FetchContent)
# renovate: datasource=github-tags depName=zeux/meshoptimizer
set(MESHOPTIMIZER_VERSION 1.3)
set(MESHOPT_INSTALL OFF)
FetchContent_Declare(meshoptimizer
  GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
  GIT_TAG v${MESHOPTIMIZER_VERSION}
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(meshoptimizer)

add_library(usdpack_core STATIC src/pack.cpp src/verify.cpp)
target_include_directories(usdpack_core PUBLIC src)
target_link_libraries(usdpack_core PUBLIC ${PXR_LIBRARIES} PRIVATE meshoptimizer)
if(MSVC)
  target_compile_definitions(usdpack_core PUBLIC NOMINMAX)
  target_compile_options(usdpack_core PUBLIC /W3)
else()
  target_compile_options(usdpack_core PUBLIC -Wall)
endif()

add_executable(usdpack src/main.cpp)
target_compile_definitions(usdpack PRIVATE
  USDPACK_VERSION="${PROJECT_VERSION}"
  USDPACK_MESHOPT_VERSION="${MESHOPTIMIZER_VERSION}")
target_link_libraries(usdpack PRIVATE usdpack_core)
if(WIN32)
  target_sources(usdpack PRIVATE src/utf8.manifest)
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(usdpack_tests tests/test_usdpack.cpp)
  target_link_libraries(usdpack_tests PRIVATE usdpack_core)
  add_test(NAME usdpack_tests COMMAND usdpack_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  add_test(NAME cli COMMAND ${CMAKE_COMMAND}
    -DUSDPACK=$<TARGET_FILE:usdpack>
    -DDATA=${CMAKE_CURRENT_SOURCE_DIR}/tests
    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli.cmake)
endif()

# A relocatable folder: the executable, the shared libraries it needs and OpenUSD's schema
# resources, which OpenUSD looks for next to its own library.
set(usd_library usd)
if(TARGET usd_m)  # A monolithic build.
  set(usd_library usd_m)
endif()
set(usd_resources $<TARGET_FILE_DIR:${usd_library}>/usd)
install(DIRECTORY ${PXR_CMAKE_DIR}/licenses/ DESTINATION licenses OPTIONAL)
install(FILES ${meshoptimizer_SOURCE_DIR}/LICENSE.md DESTINATION licenses/meshoptimizer)
install(FILES LICENSE DESTINATION licenses/usdpack)
if(WIN32)
  add_custom_command(TARGET usdpack POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_RUNTIME_DLLS:usdpack> $<TARGET_FILE_DIR:usdpack>
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
      ${usd_resources} $<TARGET_FILE_DIR:usdpack>/usd
    COMMAND_EXPAND_LISTS)
  if(BUILD_TESTING)
    add_dependencies(usdpack_tests usdpack)
  endif()
  install(TARGETS usdpack RUNTIME DESTINATION .)
  install(FILES $<TARGET_RUNTIME_DLLS:usdpack> DESTINATION .)
  install(DIRECTORY ${usd_resources} DESTINATION .)
  set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION .)
  include(InstallRequiredSystemLibraries)
else()
  # bin/usdpack finds lib/, and OpenUSD's own libraries look in their folder for the rest.
  if(APPLE)
    set_target_properties(usdpack PROPERTIES INSTALL_RPATH "@loader_path/../lib")
  else()
    set_target_properties(usdpack PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
  endif()
  install(TARGETS usdpack RUNTIME DESTINATION bin)
  install(DIRECTORY ${usd_resources} DESTINATION lib)
  # Every library that comes from the SDK folder, with the symlinks that name it.
  string(CONFIGURE [[
    file(GET_RUNTIME_DEPENDENCIES
      EXECUTABLES "$<TARGET_FILE:usdpack>"
      RESOLVED_DEPENDENCIES_VAR libraries
      UNRESOLVED_DEPENDENCIES_VAR unresolved
      POST_INCLUDE_REGEXES "^$<TARGET_FILE_DIR:@usd_library@>/"
      POST_EXCLUDE_REGEXES ".*")
    foreach(library IN LISTS libraries)
      file(INSTALL "${library}" DESTINATION "${CMAKE_INSTALL_PREFIX}/lib" FOLLOW_SYMLINK_CHAIN)
    endforeach()
    # On Linux, a library's dependencies are searched for along its own path, not the
    # executable's, so each one has to look next to itself rather than in the SDK.
    file(GLOB copies "${CMAKE_INSTALL_PREFIX}/lib/*.so*")
    foreach(copy IN LISTS copies)
      if(NOT IS_SYMLINK "${copy}")
        file(READ_ELF "${copy}" RUNPATH runpath RPATH rpath)
        if(runpath OR rpath)
          file(RPATH_SET FILE "${copy}" NEW_RPATH "$ORIGIN")
        endif()
      endif()
    endforeach()
  ]] install_libraries @ONLY)
  install(CODE "${install_libraries}")
endif()
