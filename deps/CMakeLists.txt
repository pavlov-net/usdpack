# Builds the pinned dependencies of usdpack into build/sdk, or CMAKE_INSTALL_PREFIX if given.
#
#   cmake -S deps -B build/deps
#   cmake --build build/deps --config Release
cmake_minimum_required(VERSION 3.26)
set(CMAKE_OSX_DEPLOYMENT_TARGET 13.0 CACHE STRING "The oldest macOS to run on")
project(usdpack_deps LANGUAGES C CXX)

include(ExternalProject)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(CMAKE_INSTALL_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/../build/sdk" CACHE PATH "" FORCE)
endif()
get_filename_component(sdk "${CMAKE_INSTALL_PREFIX}" ABSOLUTE)

set(common
  -DCMAKE_INSTALL_PREFIX=${sdk}
  -DCMAKE_PREFIX_PATH=${sdk}
  -DCMAKE_BUILD_TYPE=Release)
if(APPLE)
  list(APPEND common -DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
endif()
# A bare --parallel lets make start unlimited jobs, which runs out of processes or memory.
cmake_host_system_information(RESULT cores QUERY NUMBER_OF_LOGICAL_CORES)
set(build_and_install
  BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --config Release --parallel ${cores}
  INSTALL_COMMAND ${CMAKE_COMMAND} --install <BINARY_DIR> --config Release)

# The oneTBB release that OpenUSD's own build_scripts/build_usd.py uses. Renovate leaves it to
# OpenUSD updates.
ExternalProject_Add(onetbb
  GIT_REPOSITORY https://github.com/uxlfoundation/oneTBB.git
  GIT_TAG v2021.12.0
  GIT_SHALLOW TRUE
  CMAKE_ARGS ${common} -DTBB_TEST=OFF -DTBB_STRICT=OFF
  ${build_and_install})

# Core USD only: no Python, imaging, tools or optional file formats.
ExternalProject_Add(openusd
  DEPENDS onetbb
  GIT_REPOSITORY https://github.com/PixarAnimationStudios/OpenUSD.git
  # renovate: datasource=github-tags depName=PixarAnimationStudios/OpenUSD
  GIT_TAG v26.11.1
  GIT_SHALLOW TRUE
  GIT_CONFIG core.longpaths=true
  CMAKE_ARGS ${common}
    -DTBB_ROOT=${sdk}
    -DPXR_BUILD_MONOLITHIC=ON
    -DPXR_ENABLE_PYTHON_SUPPORT=OFF
    -DPXR_BUILD_IMAGING=OFF
    -DPXR_BUILD_USD_IMAGING=OFF
    -DPXR_BUILD_USDVIEW=OFF
    -DPXR_BUILD_USD_VALIDATION=OFF
    -DPXR_BUILD_EXEC=OFF
    -DPXR_BUILD_USD_TOOLS=OFF
    -DPXR_BUILD_TESTS=OFF
    -DPXR_BUILD_EXAMPLES=OFF
    -DPXR_BUILD_TUTORIALS=OFF
  ${build_and_install})

# Their licenses, which usdpack's install puts next to the binaries.
ExternalProject_Add_Step(onetbb licenses
  DEPENDEES install
  COMMAND ${CMAKE_COMMAND} -E make_directory ${sdk}/licenses/onetbb
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    <SOURCE_DIR>/LICENSE.txt <SOURCE_DIR>/third-party-programs.txt ${sdk}/licenses/onetbb)
ExternalProject_Add_Step(openusd licenses
  DEPENDEES install
  COMMAND ${CMAKE_COMMAND} -E make_directory ${sdk}/licenses/openusd
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    <SOURCE_DIR>/LICENSE.txt <SOURCE_DIR>/NOTICE.txt ${sdk}/licenses/openusd)
