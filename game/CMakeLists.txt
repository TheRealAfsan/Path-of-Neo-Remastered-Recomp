# The Matrix: Path of Neo (original Xbox), statically recompiled

cmake_minimum_required(VERSION 3.25)
project(game LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# the SDK: sdk/ here, two folders up inside the SDK's templates, a checkout beside this repository, else downloaded
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/sdk)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../..)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../XboxXBE-Recomp/cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../XboxXBE-Recomp)
else()
    include(FetchContent)
    FetchContent_Declare(xbe_sdk GIT_REPOSITORY https://github.com/TGP482/XboxXBE-Recomp.git GIT_TAG main)
    FetchContent_MakeAvailable(xbe_sdk)
    set(SDK ${xbe_sdk_SOURCE_DIR})
endif()
include(${SDK}/cmake/XbeRecomp.cmake)

# LOCAL (PON): the programs name their pdb by file name only, so no local build path is shipped
add_link_options("LINKER:/pdbaltpath:%_PDB%")
# UWP PORT: DXC's own newer dxcapi.h, ahead of the 19041 SDK's
include_directories(BEFORE ${dxc_SOURCE_DIR}/inc)

file(GLOB XBE_HOST_SOURCES CONFIGURE_DEPENDS src/*/*.cpp)
list(FILTER XBE_HOST_SOURCES EXCLUDE REGEX "/src/game/")

# partitions as xbe_symbols wrote them into config/game.toml
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS config/game.toml)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/config/game.toml)
    file(STRINGS config/game.toml GAME_PARTITIONS REGEX "^partitions *=")
    string(REGEX MATCH "[0-9]+" GAME_PARTITIONS "${GAME_PARTITIONS}")
endif()
# no config yet: build.bat writes it with xbe_symbols, the change reconfigures
if(NOT GAME_PARTITIONS)
    set(GAME_PARTITIONS 8)
endif()

# target name = GAME_EXE in build.bat, xbe = GAME_XBE
add_xbe_image(PathOfNeoRemastered default.xbe game.toml ${GAME_PARTITIONS} game)
# LOCAL (PON): the exe's version information
enable_language(RC)
target_sources(PathOfNeoRemastered PRIVATE version.rc)
# LOCAL (PON): AMD FidelityFX SDK (FSR upscaling + frame generation), headers only at build time; its signed DLLs are
# loaded at run time from beside the exe (research/fsr_license.md: AMD's redistribution terms apply to them)
set(PON_FFX_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../deps/fidelityfx" CACHE PATH "FidelityFX SDK folder (Kits/FidelityFX inside)")
if(EXISTS "${PON_FFX_SDK}/Kits/FidelityFX/api/include/ffx_api.h")
  target_include_directories(PathOfNeoRemastered SYSTEM PRIVATE "${PON_FFX_SDK}/Kits/FidelityFX")
  target_compile_definitions(PathOfNeoRemastered PRIVATE PON_HAVE_FFX=1)
  foreach(dll amd_fidelityfx_loader_dx12 amd_fidelityfx_upscaler_dx12 amd_fidelityfx_framegeneration_dx12)
    add_custom_command(TARGET PathOfNeoRemastered POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${PON_FFX_SDK}/Kits/FidelityFX/signedbin/${dll}.dll" "$<TARGET_FILE_DIR:PathOfNeoRemastered>")
  endforeach()
  message(STATUS "FidelityFX SDK: ${PON_FFX_SDK}")
else()
  message(STATUS "FidelityFX SDK not found at ${PON_FFX_SDK}: FSR off")
endif()
# LOCAL (PON) agent/shaders: the pre-built shader manifest (keys and hashes only, no shader code): the first start compiles
# it from the player's own disc (d3d12.cpp ShaderPrep). It must sit beside the exe in every release.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/config/pon_shaders.manifest")
  add_custom_command(TARGET PathOfNeoRemastered POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/config/pon_shaders.manifest" "$<TARGET_FILE_DIR:PathOfNeoRemastered>")
endif()

# LOCAL (PON): the launcher's shipped pictures beside the exe (release/launcher_pics; scripts/package_release.py ships them)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../release/launcher_pics")
  add_custom_command(TARGET PathOfNeoRemastered POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/../release/launcher_pics" "$<TARGET_FILE_DIR:PathOfNeoRemastered>/launcher_pics")
endif()

# UWP PORT: hd_pack.cpp uses C++/WinRT, with the stand-in coroutine header clang needs (as uwp/*.cpp does); PC and Xbox
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/common/hd_pack.cpp TARGET_DIRECTORY PathOfNeoRemastered PROPERTIES
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/uwp/compat" COMPILE_OPTIONS "-fdelayed-template-parsing;-w")
