include("${HOST}/desktop_module.cmake")
woplay_add_session_host(${target} "${HOST}/session_host.cpp" "${HOST}/menu_host.cpp" "${HOST}/state_store.cpp" "${HOST}/menu_effects.cpp" "${HOST}/rewind_hud.cpp"
    "${TICO}/TicoMain.cpp" "${TICO}/TicoCore.cpp" "${TICO}/UsbStorage.cpp" "${TICO}/TicoVulkan.cpp" "${TICO}/TicoShaderChain.cpp" "${TICO}/TicoSlang.cpp"
    "${TICO}/overlay/imgui_overlay.cpp" "${TICO}/overlay/overlay_ui.cpp" "${TICO}/overlay/ra_alerts.cpp" "${TICO}/overlay/tico_config.cpp" "${TICO}/overlay/translation_manager.cpp"
    "${TICO}/deps/SPIRV-Reflect/spirv_reflect.c" "${IMGUI}/backends/imgui_impl_vulkan.cpp")
if(core_definition STREQUAL "WOPLAY_SNES9X" OR core_definition STREQUAL "WOPLAY_GENESIS")
    target_sources(${target} PRIVATE "${HOST}/shader_workspace.cpp" "${HOST}/netplay.cpp" "${HOST}/local_play.cpp" "${HOST}/link_room.cpp")
endif()
if(core_definition STREQUAL "WOPLAY_PSP")
    target_sources(${target} PRIVATE "${HOST}/shader_workspace.cpp")
endif()
if(NOT DEFINED module_descriptor)
    set(module_descriptor "${CMAKE_CURRENT_SOURCE_DIR}/module.json")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${module_descriptor}")
file(READ "${module_descriptor}" descriptor_json)
if(core_definition STREQUAL "WOPLAY_SNES9X")
    # Both SFC implementations share host features, but each owns its launch session.
    string(JSON snes_id GET "${descriptor_json}" id)
    string(JSON snes_name GET "${descriptor_json}" name)
    if(NOT "${target}" STREQUAL "woplay-${snes_id}")
        message(FATAL_ERROR "SFC target ${target} does not match module ${snes_id}")
    endif()
    target_compile_definitions(${target} PRIVATE WOPLAY_SNES_ID="${snes_id}" WOPLAY_SNES_NAME="${snes_name}")
endif()
if(NOT DEFINED core_version)
    string(JSON core_version GET "${descriptor_json}" version)
endif()
target_compile_definitions(${target} PRIVATE WOPLAY_HOST ${core_definition} IMGUI_IMPL_VULKAN_NO_PROTOTYPES TICO_APP_VERSION="${core_version}")
target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated" "${FRONTEND}/modules/frontend/src/online" "${FRONTEND}/modules/rendering/src/effects"
    "${IMGUI}" "${IMGUI}/backends" "${FRONTEND}/third_party/json/include/nlohmann" "${TICO}" "${TICO}/deps" "${TICO}/deps/volk" "${TICO}/deps/vulkan-headers" "${TICO}/deps/SPIRV-Reflect" "${LRC}/include")
if(APPLE)
    set(host_core_libraries ${core_libraries})
else()
    set(host_core_libraries "-Wl,--start-group" ${core_libraries} "-Wl,--end-group")
endif()
target_link_libraries(${target} PRIVATE gbs::core_ui ${host_core_libraries} rcheevos glslang glslang-default-resource-limits Threads::Threads)
if(GBS_PLATFORM STREQUAL "switch")
    target_sources(${target} PRIVATE "${TICO}/TicoStubs.cpp")
    set(MESA_NVK_DIR "${ROOT}/../mesa-switch/builddir-gbs-switch" CACHE PATH "Switch Mesa NVK build")
    set(NVK "${MESA_NVK_DIR}/src/nouveau/vulkan/libvulkan.a")
    if(NOT EXISTS "${NVK}")
        message(FATAL_ERROR "Set MESA_NVK_DIR to the Switch Mesa NVK build")
    endif()
    target_compile_definitions(${target} PRIVATE VK_USE_PLATFORM_VI_NN DISABLE_LOGGING LIBARCHIVE_STATIC)
    target_include_directories(${target} PRIVATE "$ENV{DEVKITPRO}/portlibs/switch/include" "$ENV{DEVKITPRO}/portlibs/switch/include/SDL2"
        "${TICO}/deps/usbhsfs/include")
    target_link_directories(${target} PRIVATE "$ENV{DEVKITPRO}/portlibs/switch/lib" "${TICO}/deps/usbhsfs/lib"
        "${MESA_NVK_DIR}/src/nouveau/lib")
    target_link_libraries(${target} PRIVATE "${NVK}" SDL2_mixer mpg123 modplug opusfile opus vorbisidec ogg
        SDL2 archive curl sodium mbedtls mbedx509 mbedcrypto expat bz2 lzma lz4 z zstd usbhsfs usbntfs nx m)
    set_target_properties(${target} PROPERTIES SUFFIX ".elf")
    find_program(ELF2NRO elf2nro HINTS "$ENV{DEVKITPRO}/tools/bin" REQUIRED)
    find_program(NACPTOOL nacptool HINTS "$ENV{DEVKITPRO}/tools/bin" REQUIRED)
    set(TICO_ROMFS "${CMAKE_CURRENT_BINARY_DIR}/tico-romfs")
    set(SIDEBAR_FONT "${FRONTEND}/assets/fonts/MaterialIcons-Regular.ttf")
    file(GLOB_RECURSE tico_romfs_assets CONFIGURE_DEPENDS
        "${TICO}/assets/*" "${TICO}/fonts/*" "${TICO}/lang/*" "${TICO}/shaders/*")
    add_custom_command(OUTPUT core.nacp
        COMMAND "${NACPTOOL}" --create "WoPlay ${core_name}" "WoPlay" "${core_version}" core.nacp
        DEPENDS "${module_descriptor}" VERBATIM)
    add_custom_command(OUTPUT ${target}.nro
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${TICO_ROMFS}/module"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/assets" "${TICO_ROMFS}/assets"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/fonts" "${TICO_ROMFS}/fonts"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${resources}/lang" "${TICO_ROMFS}/lang"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/shaders" "${TICO_ROMFS}/shaders"
        COMMAND "${CMAKE_COMMAND}" -E copy "${resources}/settings.json" "${TICO_ROMFS}/module/settings.json"
        COMMAND "${CMAKE_COMMAND}" -E copy "${SIDEBAR_FONT}" "${TICO_ROMFS}/fonts/"
        COMMAND "${ELF2NRO}" "$<TARGET_FILE:${target}>" ${target}.nro --nacp=core.nacp --romfsdir=${TICO_ROMFS}
        DEPENDS ${target} core.nacp ${tico_romfs_assets} "${SIDEBAR_FONT}" "${resources}/settings.json" VERBATIM)
    add_custom_target(${target}_nro ALL DEPENDS ${target}.nro)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${target}.nro" DESTINATION .)
elseif(GBS_PLATFORM STREQUAL "windows")
    enable_language(RC)
    set_property(SOURCE "${HOST}/windows.rc" APPEND PROPERTY OBJECT_DEPENDS "${HOST}/windows.manifest")
    target_sources(${target} PRIVATE "${HOST}/windows.rc" "${TICO}/deps/volk/volk.c" "${IMGUI}/backends/imgui_impl_sdl2.cpp")
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "The WoPlay Windows core requires a 64-bit toolchain")
    endif()
    find_package(SDL2 REQUIRED CONFIG)
    find_package(SDL2_mixer REQUIRED CONFIG)
    find_package(CURL REQUIRED)
    find_package(LibArchive REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
    pkg_get_variable(sodium_library_dir libsodium libdir)
    get_filename_component(sodium_bin "${sodium_library_dir}/../bin" ABSOLUTE)
    get_filename_component(compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    target_compile_definitions(${target} PRIVATE VK_NO_PROTOTYPES NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(${target} PRIVATE crypt32 ws2_32 z SDL2::SDL2main SDL2::SDL2 SDL2_mixer::SDL2_mixer
        CURL::libcurl LibArchive::LibArchive PkgConfig::SODIUM)
    install(TARGETS ${target} RUNTIME_DEPENDENCY_SET ${target}_runtime RUNTIME DESTINATION .)
    install(RUNTIME_DEPENDENCY_SET ${target}_runtime
        DIRECTORIES "$<TARGET_FILE_DIR:SDL2::SDL2>" "${compiler_bin}" "${sodium_bin}" ${core_runtime_dirs}
        PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
        POST_EXCLUDE_REGEXES ".*[/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\].*"
        RUNTIME DESTINATION .)
elseif(GBS_PLATFORM STREQUAL "ios")
    target_sources(${target} PRIVATE "${TICO}/deps/volk/volk.c" "${IMGUI}/backends/imgui_impl_sdl2.cpp")
    include("${HOST}/ios_module.cmake")
    woplay_link_ios(${target})
elseif(ANDROID)
    target_sources(${target} PRIVATE "${TICO}/deps/volk/volk.c" "${IMGUI}/backends/imgui_impl_sdl2.cpp")
    include("${HOST}/android_module.cmake")
    woplay_link_android(${target})
elseif(GBS_PLATFORM MATCHES "^(linux|macos)$")
    target_sources(${target} PRIVATE "${TICO}/deps/volk/volk.c" "${IMGUI}/backends/imgui_impl_sdl2.cpp")
    woplay_link_posix(${target})
else()
    message(FATAL_ERROR "Unsupported ${core_name} module platform: ${GBS_PLATFORM}")
endif()
