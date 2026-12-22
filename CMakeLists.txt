cmake_minimum_required(VERSION 3.20)
project(obs-vkshare VERSION 0.1.0 LANGUAGES C)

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

# --- OBS Studio input source plugin: obs-vkshare.so ---
# OBS loads plugins via dlopen() and resolves libobs symbols from the host process.
add_library(obs-vkshare MODULE src/obs_vkshare_plugin.c)
target_include_directories(obs-vkshare PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${OBS_INCLUDE_DIR}
    ${SIMDE_INCLUDE_DIR}
)
set_target_properties(obs-vkshare PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs-vkshare"
    C_VISIBILITY_PRESET hidden
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(obs-vkshare PRIVATE -Wall -Wextra)
    if(UNIX AND NOT APPLE)
        target_link_options(obs-vkshare PRIVATE "-Wl,--allow-shlib-undefined")
    endif()
endif()

install(TARGETS obs-vkshare
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins"
)

# --- Protocol unit tests ---
option(OBS_VKSHARE_BUILD_TESTS "Build obs-vkshare protocol tests" ON)
if(OBS_VKSHARE_BUILD_TESTS)
    enable_testing()
    add_executable(obs_vkshare_proto_test tests/test_proto.c)
    target_include_directories(obs_vkshare_proto_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(obs_vkshare_proto_test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME obs_vkshare_proto_test COMMAND obs_vkshare_proto_test)
endif()

# --- Optional Vulkan zero-copy demo producer & C/Python sender library ---
option(OBS_VKSHARE_BUILD_DEMO "Build the Vulkan vkshare_obs_demo producer and sender library" ON)
if(OBS_VKSHARE_BUILD_DEMO)
    set(VKSHARE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../vkshare" CACHE PATH "Path to vkshare repo")
    find_path(VKSHARE_INCLUDE_DIR NAMES vkshare.h HINTS "${VKSHARE_ROOT}/include" /usr/include /usr/local/include)
    find_library(VKSHARE_LIBRARY NAMES vkshare HINTS "${VKSHARE_ROOT}/build" /usr/lib /usr/local/lib)

    set(VK_LIB_HINTS /usr/lib /usr/lib64 /usr/lib/x86_64-linux-gnu /usr/local/lib)
    if(NOT Vulkan_LIBRARY)
        find_library(Vulkan_LIBRARY NAMES vulkan HINTS ${VK_LIB_HINTS})
        if(NOT Vulkan_LIBRARY)
            find_file(Vulkan_LIBRARY NAMES libvulkan.so.1 libvulkan.so HINTS ${VK_LIB_HINTS})
        endif()
    endif()
    find_package(Vulkan QUIET)
    find_program(GLSLC_EXECUTABLE NAMES glslc HINTS /usr/bin /usr/local/bin "$ENV{CONDA_PREFIX}/bin")

    if(VKSHARE_INCLUDE_DIR AND VKSHARE_LIBRARY AND Vulkan_FOUND)
        # Reusable C/Python DMA-BUF sender library (libvkshare_obs_sender.so)
        add_library(vkshare_obs_sender SHARED src/vkshare_obs_sender.c)
        target_include_directories(vkshare_obs_sender PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${VKSHARE_INCLUDE_DIR}
        )
        target_link_libraries(vkshare_obs_sender PRIVATE ${VKSHARE_LIBRARY} Vulkan::Vulkan)
        set_target_properties(vkshare_obs_sender PROPERTIES
            C_VISIBILITY_PRESET hidden
            BUILD_RPATH "${VKSHARE_ROOT}/build"
        )
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(vkshare_obs_sender PRIVATE -Wall -Wextra)
            if(UNIX AND NOT APPLE)
                target_link_options(vkshare_obs_sender PRIVATE "-Wl,--allow-shlib-undefined")
            endif()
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

            add_executable(vkshare_obs_demo
                examples/vkshare_obs_demo.c
                "${DEMO_SPV_HEADER}"
            )
            target_include_directories(vkshare_obs_demo PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_BINARY_DIR}
                ${VKSHARE_INCLUDE_DIR}
            )
            target_link_libraries(vkshare_obs_demo PRIVATE ${VKSHARE_LIBRARY} Vulkan::Vulkan)
            set_target_properties(vkshare_obs_demo PROPERTIES
                BUILD_RPATH "${VKSHARE_ROOT}/build"
            )
            if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
                target_compile_options(vkshare_obs_demo PRIVATE -Wall -Wextra)
                if(UNIX AND NOT APPLE)
                    target_link_options(vkshare_obs_demo PRIVATE "-Wl,--allow-shlib-undefined")
                endif()
            endif()
        else()
            message(STATUS "Skipping vkshare_obs_demo (glslc not found)")
        endif()
    else()
        message(STATUS "Skipping vkshare_obs_demo and vkshare_obs_sender (need vkshare + Vulkan)")
    endif()
endif()
