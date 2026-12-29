cmake_minimum_required(VERSION 3.20)
project(obs-vkinterop VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)

# --- Locate OBS Studio (libobs) headers (system or Flatpak install) ---
set(OBS_INCLUDE_HINTS
    /usr/include/obs
    /usr/local/include/obs
    /var/lib/flatpak/app/com.obsproject.Studio/x86_64/stable/active/files/include/obs
    "$ENV{HOME}/.local/share/flatpak/app/com.obsproject.Studio/x86_64/stable/active/files/include/obs"
)
find_path(OBS_INCLUDE_DIR
    NAMES obs-module.h
    HINTS ${OBS_INCLUDE_HINTS}
)
if(NOT OBS_INCLUDE_DIR)
    message(FATAL_ERROR "Could not find obs-module.h. Install libobs-dev or Flatpak OBS Studio, or pass -DOBS_INCLUDE_DIR=...")
endif()
message(STATUS "Found OBS headers: ${OBS_INCLUDE_DIR}")

find_path(SIMDE_INCLUDE_DIR
    NAMES simde/x86/sse2.h
    HINTS /usr/include /usr/local/include "${OBS_INCLUDE_DIR}/.."
)
if(NOT SIMDE_INCLUDE_DIR)
    set(SIMDE_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/compat")
endif()

# --- OBS Studio input source plugin: obs-vkinterop.so ---
# OBS loads plugins via dlopen() and resolves libobs symbols from the host process.
add_library(obs-vkinterop MODULE src/obs_vkinterop_plugin.c)
target_include_directories(obs-vkinterop PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${OBS_INCLUDE_DIR}
    ${SIMDE_INCLUDE_DIR}
)
set_target_properties(obs-vkinterop PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs-vkinterop"
    C_VISIBILITY_PRESET hidden
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(obs-vkinterop PRIVATE -Wall -Wextra)
    if(UNIX AND NOT APPLE)
        target_link_options(obs-vkinterop PRIVATE "-Wl,--allow-shlib-undefined")
    endif()
endif()

install(TARGETS obs-vkinterop
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins"
)
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/include/obs_vkinterop_proto.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/obs_vkinterop_sender.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)

# --- Protocol unit tests ---
option(OBS_VKINTEROP_BUILD_TESTS "Build obs-vkinterop protocol tests" ON)
if(OBS_VKINTEROP_BUILD_TESTS)
    enable_testing()
    add_executable(obs_vkinterop_proto_test tests/test_proto.c)
    target_include_directories(obs_vkinterop_proto_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(obs_vkinterop_proto_test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME obs_vkinterop_proto_test COMMAND obs_vkinterop_proto_test)
endif()

# --- Optional Vulkan zero-copy demo producer & C/Python sender library ---
option(OBS_VKINTEROP_BUILD_DEMO "Build the Vulkan vkinterop_obs_demo producer and sender library" ON)
if(OBS_VKINTEROP_BUILD_DEMO)
    set(VKINTEROP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../vkinterop" CACHE PATH "Path to vkinterop repo")
    find_path(VKINTEROP_INCLUDE_DIR NAMES vkinterop.h HINTS "${VKINTEROP_ROOT}/include" /usr/include /usr/local/include)
    find_library(VKINTEROP_LIBRARY NAMES vkinterop HINTS "${VKINTEROP_ROOT}/build" /usr/lib /usr/local/lib)

    set(VK_LIB_HINTS /usr/lib /usr/lib64 /usr/lib/x86_64-linux-gnu /usr/local/lib)
    if(NOT Vulkan_LIBRARY)
        find_library(Vulkan_LIBRARY NAMES vulkan HINTS ${VK_LIB_HINTS})
        if(NOT Vulkan_LIBRARY)
            find_file(Vulkan_LIBRARY NAMES libvulkan.so.1 libvulkan.so HINTS ${VK_LIB_HINTS})
        endif()
    endif()
    find_package(Vulkan QUIET)
    find_program(GLSLC_EXECUTABLE NAMES glslc HINTS /usr/bin /usr/local/bin "$ENV{CONDA_PREFIX}/bin")

    if(VKINTEROP_INCLUDE_DIR AND VKINTEROP_LIBRARY AND Vulkan_FOUND)
        # Reusable C/Python DMA-BUF sender library (libvkinterop_obs_sender.so)
        add_library(vkinterop_obs_sender SHARED src/vkinterop_obs_sender.c)
        target_include_directories(vkinterop_obs_sender PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${VKINTEROP_INCLUDE_DIR}
        )
        target_link_libraries(vkinterop_obs_sender PRIVATE ${VKINTEROP_LIBRARY} Vulkan::Vulkan)
        set_target_properties(vkinterop_obs_sender PROPERTIES
            C_VISIBILITY_PRESET hidden
            BUILD_RPATH "${VKINTEROP_ROOT}/build"
        )
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(vkinterop_obs_sender PRIVATE -Wall -Wextra)
            if(UNIX AND NOT APPLE)
                target_link_options(vkinterop_obs_sender PRIVATE "-Wl,--allow-shlib-undefined")
            endif()
        endif()

        add_executable(obs_vkinterop_sender_test tests/test_sender_external.c)
        target_include_directories(obs_vkinterop_sender_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(obs_vkinterop_sender_test PRIVATE vkinterop_obs_sender)
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(obs_vkinterop_sender_test PRIVATE -Wall -Wextra)
            if(UNIX AND NOT APPLE)
                target_link_options(obs_vkinterop_sender_test PRIVATE "-Wl,--allow-shlib-undefined")
            endif()
        endif()
        if(OBS_VKINTEROP_BUILD_TESTS)
            add_test(NAME obs_vkinterop_sender_test COMMAND obs_vkinterop_sender_test)
        endif()

        if(GLSLC_EXECUTABLE)
            set(DEMO_SPV_HEADER "${CMAKE_CURRENT_BINARY_DIR}/demo_comp_spv.h")
            add_custom_command(
                OUTPUT "${DEMO_SPV_HEADER}"
                COMMAND "${GLSLC_EXECUTABLE}" -O -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/shaders/demo.comp" -o "${DEMO_SPV_HEADER}.inc"
                COMMAND "${CMAKE_COMMAND}" -DINPUT="${DEMO_SPV_HEADER}.inc" -DOUTPUT="${DEMO_SPV_HEADER}"
                        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/wrap_spv.cmake"
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/demo.comp"
                        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/wrap_spv.cmake"
                COMMENT "Compiling shaders/demo.comp to embedded SPIR-V"
            )

            add_executable(vkinterop_obs_demo
                examples/vkinterop_obs_demo.c
                "${DEMO_SPV_HEADER}"
            )
            target_include_directories(vkinterop_obs_demo PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_BINARY_DIR}
                ${VKINTEROP_INCLUDE_DIR}
            )
            target_link_libraries(vkinterop_obs_demo PRIVATE ${VKINTEROP_LIBRARY} Vulkan::Vulkan)
            set_target_properties(vkinterop_obs_demo PROPERTIES
                BUILD_RPATH "${VKINTEROP_ROOT}/build"
            )
            if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
                target_compile_options(vkinterop_obs_demo PRIVATE -Wall -Wextra)
                if(UNIX AND NOT APPLE)
                    target_link_options(vkinterop_obs_demo PRIVATE "-Wl,--allow-shlib-undefined")
                endif()
            endif()
        else()
            message(STATUS "Skipping vkinterop_obs_demo (glslc not found)")
        endif()
    else()
        message(STATUS "Skipping vkinterop_obs_demo and vkinterop_obs_sender (need vkinterop + Vulkan)")
    endif()
endif()
