cmake_minimum_required(VERSION 3.21)
project(WoPlay_mGBA LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
if(UNIX AND NOT CMAKE_CROSSCOMPILING)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
set(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(frontend_default "${ROOT}/../WoPlay")
if(NOT EXISTS "${frontend_default}/CMakeLists.txt")
    set(frontend_default "${ROOT}/../GBAStationEX")
endif()
set(FRONTEND "${frontend_default}" CACHE PATH "WoPlay frontend source")
set(TICO "${ROOT}/tico")
set(IMGUI "${FRONTEND}/third_party/imgui")
if(NOT WOPLAY_EMBEDDED_IOS)
    set(GBS_CORE_SDK_ONLY ON CACHE BOOL "" FORCE)
endif()
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
if(ANDROID)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig TRUE)
    set(OPENSSL_USE_STATIC_LIBS TRUE)
endif()
find_package(Threads REQUIRED)
if(NOT WOPLAY_EMBEDDED_IOS)
    add_subdirectory("${FRONTEND}" sdk EXCLUDE_FROM_ALL)
endif()
set(GBS_THIRD_PARTY "${FRONTEND}/third_party")
set(GBS_VULKAN_GLASS ON)
include("${FRONTEND}/cmake/dependencies/GlassShaders.cmake")

include(FetchContent)
function(woplay_dependency variable name local marker repository revision)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/deps/${local}")
    if(NOT EXISTS "${source}/${marker}")
        FetchContent_Declare(${name} GIT_REPOSITORY "${repository}" GIT_TAG "${revision}"
            GIT_SUBMODULES "" SOURCE_SUBDIR woplay-source-only)
        FetchContent_MakeAvailable(${name})
        set(source "${${name}_SOURCE_DIR}")
    endif()
    set(${variable} "${source}" PARENT_SCOPE)
endfunction()
woplay_dependency(LRC woplay_libretro libretro-common include/libretro.h
    https://github.com/libretro/libretro-common.git 52781c4a8b5aae19d858f4a2326c8f8308c70f54)

foreach(option IN ITEMS ENABLE_OPT ENABLE_HLSL ENABLE_GLSLANG_BINARIES GLSLANG_TESTS
                        BUILD_EXTERNAL ENABLE_SPVREMAPPER GLSLANG_ENABLE_INSTALL)
    set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
if(NOT TARGET glslang)
    add_subdirectory("${TICO}/deps/glslang" glslang EXCLUDE_FROM_ALL)
endif()
set(LIBMGBA_ONLY ON CACHE BOOL "" FORCE)
set(BUILD_LIBRETRO ON CACHE BOOL "" FORCE)
set(LIBRETRO_STATIC ON CACHE BOOL "" FORCE)
add_subdirectory("${ROOT}" mgba EXCLUDE_FROM_ALL)

target_sources(mgba_libretro PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/link_core.c" "${ROOT}/src/gba/sio/lockstep.c")

file(GLOB rcheevos_sources "${ROOT}/rcheevos/src/*.c" "${ROOT}/rcheevos/src/*/*.c")
list(FILTER rcheevos_sources EXCLUDE REGEX "rc_client_external\\.c$")
add_library(rcheevos STATIC ${rcheevos_sources})
target_include_directories(rcheevos PUBLIC "${ROOT}/rcheevos/include" PRIVATE "${LRC}/include")
target_compile_definitions(rcheevos PUBLIC RC_CLIENT_SUPPORTS_HASH)

set(sources
    shader_workspace.cpp link_play.cpp link_room.cpp session_host.cpp menu_host.cpp state_store.cpp menu_effects.cpp rewind_hud.cpp
    "${TICO}/TicoMain.cpp" "${TICO}/TicoCore.cpp" "${TICO}/UsbStorage.cpp"
    "${TICO}/TicoVulkan.cpp" "${TICO}/TicoShaderChain.cpp" "${TICO}/TicoSlang.cpp"
    "${TICO}/overlay/imgui_overlay.cpp" "${TICO}/overlay/overlay_ui.cpp" "${TICO}/overlay/ra_alerts.cpp"
    "${TICO}/overlay/tico_config.cpp" "${TICO}/overlay/translation_manager.cpp"
    "${TICO}/deps/SPIRV-Reflect/spirv_reflect.c" "${IMGUI}/backends/imgui_impl_vulkan.cpp")
if(GBS_PLATFORM STREQUAL "switch")
    list(APPEND sources "${TICO}/TicoStubs.cpp")
else()
    list(APPEND sources "${TICO}/deps/volk/volk.c")
    if(NOT WOPLAY_EMBEDDED_IOS)
        list(APPEND sources "${IMGUI}/backends/imgui_impl_sdl2.cpp")
    endif()
endif()
if(ANDROID)
    add_library(woplay-mgba SHARED ${sources})
    set_target_properties(woplay-mgba PROPERTIES OUTPUT_NAME woplay_mgba)
    target_link_options(woplay-mgba PRIVATE "LINKER:-z,max-page-size=16384" "LINKER:-z,common-page-size=16384")
elseif(WOPLAY_EMBEDDED_IOS)
    add_library(woplay-mgba STATIC ${sources})
    target_compile_definitions(woplay-mgba PRIVATE WOPLAY_EMBEDDED_IOS)
else()
    include("${CMAKE_CURRENT_SOURCE_DIR}/desktop_module.cmake")
    woplay_add_session_host(woplay-mgba ${sources})
endif()
target_include_directories(woplay-mgba PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${FRONTEND}/modules/frontend/src/online" "${FRONTEND}/modules/rendering/src/effects" "${IMGUI}" "${IMGUI}/backends"
    "${FRONTEND}/third_party/json/include/nlohmann"
    "${TICO}" "${TICO}/deps" "${TICO}/deps/volk" "${TICO}/deps/vulkan-headers"
    "${TICO}/deps/SPIRV-Reflect" "${ROOT}/src/platform/libretro"
    "${LRC}/include")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/module/module.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/module/module.json" module_manifest)
string(JSON module_version GET "${module_manifest}" version)
target_compile_definitions(woplay-mgba PRIVATE WOPLAY_HOST IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    TICO_APP_VERSION="${module_version}")
if(WOPLAY_EMBEDDED_IOS)
    target_link_libraries(woplay-mgba PRIVATE gbs::menus)
else()
    target_link_libraries(woplay-mgba PRIVATE gbs::core_ui)
endif()
target_link_libraries(woplay-mgba PRIVATE mgba_libretro rcheevos glslang
    glslang-default-resource-limits Threads::Threads)

if(GBS_PLATFORM STREQUAL "switch")
    set(MESA_NVK_DIR "${ROOT}/../mesa-switch/builddir-gbs-switch" CACHE PATH "Switch Mesa NVK build")
    set(NVK "${MESA_NVK_DIR}/src/nouveau/vulkan/libvulkan.a")
    if(NOT EXISTS "${NVK}")
        message(FATAL_ERROR "Set MESA_NVK_DIR to the Switch Mesa NVK build")
    endif()
    target_compile_definitions(woplay-mgba PRIVATE VK_USE_PLATFORM_VI_NN DISABLE_LOGGING LIBARCHIVE_STATIC)
    target_include_directories(woplay-mgba PRIVATE "$ENV{DEVKITPRO}/portlibs/switch/include" "$ENV{DEVKITPRO}/portlibs/switch/include/SDL2"
        "${TICO}/deps/usbhsfs/include")
    target_link_directories(woplay-mgba PRIVATE "$ENV{DEVKITPRO}/portlibs/switch/lib" "${TICO}/deps/usbhsfs/lib"
        "${MESA_NVK_DIR}/src/nouveau/lib")
    target_link_libraries(woplay-mgba PRIVATE "${NVK}" SDL2_mixer mpg123 modplug opusfile opus vorbisidec ogg
        SDL2 archive curl sodium mbedtls mbedx509 mbedcrypto expat bz2 lzma lz4 z zstd usbhsfs usbntfs nx m)
    set_target_properties(woplay-mgba PROPERTIES SUFFIX ".elf")
    find_program(ELF2NRO elf2nro HINTS "$ENV{DEVKITPRO}/tools/bin" REQUIRED)
    find_program(NACPTOOL nacptool HINTS "$ENV{DEVKITPRO}/tools/bin" REQUIRED)
    set(TICO_ROMFS "${CMAKE_CURRENT_BINARY_DIR}/tico-romfs")
    set(SIDEBAR_FONT "${FRONTEND}/assets/fonts/MaterialIcons-Regular.ttf")
    file(GLOB_RECURSE tico_romfs_assets CONFIGURE_DEPENDS
        "${TICO}/assets/*" "${TICO}/fonts/*" "${TICO}/lang/*" "${TICO}/shaders/*")
    add_custom_command(OUTPUT core.nacp
        COMMAND "${NACPTOOL}" --create "WoPlay mGBA" "WoPlay" "${module_version}" core.nacp
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/module/module.json" VERBATIM)
    add_custom_command(OUTPUT woplay-mgba.nro
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${TICO_ROMFS}/module"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/assets" "${TICO_ROMFS}/assets"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/fonts" "${TICO_ROMFS}/fonts"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/lang" "${TICO_ROMFS}/lang"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${TICO}/shaders" "${TICO_ROMFS}/shaders"
        COMMAND "${CMAKE_COMMAND}" -E copy "${TICO}/module/settings.json" "${TICO_ROMFS}/module/settings.json"
        COMMAND "${CMAKE_COMMAND}" -E copy "${SIDEBAR_FONT}" "${TICO_ROMFS}/fonts/"
        COMMAND "${ELF2NRO}" "$<TARGET_FILE:woplay-mgba>" woplay-mgba.nro --nacp=core.nacp --romfsdir=${TICO_ROMFS}
        DEPENDS woplay-mgba core.nacp ${tico_romfs_assets} "${SIDEBAR_FONT}" "${TICO}/module/settings.json" VERBATIM)
    add_custom_target(woplay_mgba_nro ALL DEPENDS woplay-mgba.nro)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/woplay-mgba.nro" DESTINATION .)
elseif(GBS_PLATFORM STREQUAL "windows")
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
    target_compile_definitions(woplay-mgba PRIVATE VK_NO_PROTOTYPES NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(woplay-mgba PRIVATE crypt32 ws2_32 z SDL2::SDL2main SDL2::SDL2 SDL2_mixer::SDL2_mixer
        CURL::libcurl LibArchive::LibArchive PkgConfig::SODIUM)
    install(TARGETS woplay-mgba RUNTIME_DEPENDENCY_SET mgba_runtime RUNTIME DESTINATION .)
    install(RUNTIME_DEPENDENCY_SET mgba_runtime
        DIRECTORIES "$<TARGET_FILE_DIR:SDL2::SDL2>" "${compiler_bin}" "${sodium_bin}"
        PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
        POST_EXCLUDE_REGEXES ".*[/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\].*"
        RUNTIME DESTINATION .)
elseif(GBS_PLATFORM STREQUAL "linux")
    woplay_link_posix(woplay-mgba)
elseif(GBS_PLATFORM STREQUAL "android")
    set(WOPLAY_ANDROID_SDL_LIBRARY "" CACHE FILEPATH "SDL2 shared library from the WoPlay Android build")
    set(WOPLAY_SDL_MIXER_SOURCE "" CACHE PATH "SDL_mixer source for Android")
    set(WOPLAY_LIBARCHIVE_SOURCE "" CACHE PATH "libarchive source for Android")
    set(WOPLAY_ANDROID_CURL_LIBRARY "" CACHE FILEPATH "libcurl archive from the WoPlay Android build")
    find_package(OpenSSL REQUIRED)
    add_library(SDL2::SDL2 SHARED IMPORTED GLOBAL)
    set_target_properties(SDL2::SDL2 PROPERTIES IMPORTED_LOCATION "${WOPLAY_ANDROID_SDL_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${WOPLAY_SDL_SOURCE_DIR}/include")
    add_library(SDL2::SDL2-static INTERFACE IMPORTED)
    target_link_libraries(SDL2::SDL2-static INTERFACE SDL2::SDL2)
    foreach(feature IN ITEMS FLAC GME MOD MIDI OPUS WAVPACK VORBIS CMD SAMPLES INSTALL)
        set(SDL2MIXER_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()
    add_subdirectory("${WOPLAY_SDL_MIXER_SOURCE}" mixer EXCLUDE_FROM_ALL)
    foreach(feature IN ITEMS TEST INSTALL BZip2 LIBXML2 EXPAT OPENSSL NETTLE CNG LIBB2 LZ4 ZSTD TAR CPIO CAT UNZIP XATTR ACL)
        set(ENABLE_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()
    add_subdirectory("${WOPLAY_LIBARCHIVE_SOURCE}" archive EXCLUDE_FROM_ALL)
    target_compile_definitions(woplay-mgba PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR LIBARCHIVE_STATIC)
    target_include_directories(woplay-mgba PRIVATE "${WOPLAY_ANDROID_DEPS}/include" "${FRONTEND}/third_party/curl/include")
    target_link_libraries(woplay-mgba PRIVATE SDL2::SDL2 SDL2_mixer::SDL2_mixer-static archive_static
        "${WOPLAY_ANDROID_CURL_LIBRARY}" "${WOPLAY_ANDROID_DEPS}/lib/libsodium.a"
        OpenSSL::SSL OpenSSL::Crypto z log android ${CMAKE_DL_LIBS})
    install(TARGETS woplay-mgba LIBRARY DESTINATION .)
elseif(GBS_PLATFORM STREQUAL "macos" OR WOPLAY_EMBEDDED_IOS)
    if(NOT WOPLAY_EMBEDDED_IOS)
        find_package(SDL2 REQUIRED CONFIG)
        find_package(CURL REQUIRED)
        find_library(MOLTENVK MoltenVK REQUIRED)
    endif()
    woplay_dependency(MIXER_SOURCE woplay_mixer SDL_mixer CMakeLists.txt
        https://github.com/libsdl-org/SDL_mixer.git 10e46b2ffe798159e6c5d386bfc63364cd155b93)
    woplay_dependency(ARCHIVE_SOURCE woplay_archive libarchive CMakeLists.txt
        https://github.com/libarchive/libarchive.git 4a5944b726d24c8e86589ad09cef958c6f1a6e9c)
    foreach(feature IN ITEMS FLAC GME MOD MP3 MIDI OPUS WAVPACK VORBIS CMD SAMPLES INSTALL)
        set(SDL2MIXER_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()
    add_subdirectory("${MIXER_SOURCE}" mixer EXCLUDE_FROM_ALL)
    foreach(feature IN ITEMS TEST INSTALL BZip2 LIBXML2 EXPAT OPENSSL NETTLE CNG LIBB2 LZ4 ZSTD TAR CPIO CAT UNZIP)
        set(ENABLE_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()
    add_subdirectory("${ARCHIVE_SOURCE}" archive EXCLUDE_FROM_ALL)
    if(WOPLAY_EMBEDDED_IOS)
        add_library(sodium_local STATIC IMPORTED)
        set_target_properties(sodium_local PROPERTIES IMPORTED_LOCATION "${WOPLAY_IOS_DEPS}/lib/libsodium.a"
            INTERFACE_INCLUDE_DIRECTORIES "${WOPLAY_IOS_DEPS}/include")
        set(MOLTENVK "@executable_path/Frameworks/MoltenVK.framework/MoltenVK")
    else()
        woplay_dependency(SODIUM_SOURCE woplay_sodium libsodium configure
            https://github.com/jedisct1/libsodium.git db1238f0a509de16b4bc323def5e68fdee78adda)
        include(ExternalProject)
        set(SODIUM_PREFIX "${CMAKE_CURRENT_BINARY_DIR}/sodium")
        file(MAKE_DIRECTORY "${SODIUM_PREFIX}/include")
        ExternalProject_Add(sodium_build SOURCE_DIR "${SODIUM_SOURCE}"
            CONFIGURE_COMMAND <SOURCE_DIR>/configure --prefix=${SODIUM_PREFIX} --disable-shared --enable-static
            BUILD_COMMAND make -j4 INSTALL_COMMAND make install
            BUILD_BYPRODUCTS "${SODIUM_PREFIX}/lib/libsodium.a")
        add_library(sodium_local STATIC IMPORTED)
        set_target_properties(sodium_local PROPERTIES IMPORTED_LOCATION "${SODIUM_PREFIX}/lib/libsodium.a"
            INTERFACE_INCLUDE_DIRECTORIES "${SODIUM_PREFIX}/include")
        add_dependencies(sodium_local sodium_build)
    endif()
    target_compile_definitions(woplay-mgba PRIVATE VK_NO_PROTOTYPES WOPLAY_MOLTENVK="${MOLTENVK}")
    target_link_libraries(woplay-mgba PRIVATE SDL2::SDL2 SDL2_mixer::SDL2_mixer-static
        CURL::libcurl archive_static sodium_local z ${CMAKE_DL_LIBS})
    if(WOPLAY_EMBEDDED_IOS)
        return()
    endif()
    install(TARGETS woplay-mgba LIBRARY DESTINATION .)
else()
    message(FATAL_ERROR "WoPlay mGBA does not have a build for ${GBS_PLATFORM}")
endif()

install(FILES module/module.json icon.png "${TICO}/module/settings.json" DESTINATION .)
install(DIRECTORY "${TICO}/lang" "${TICO}/shaders" "${TICO}/module/gamelists" DESTINATION .)
install(DIRECTORY "${FRONTEND}/assets/fonts" DESTINATION ui/assets)
install(FILES "${FRONTEND}/assets/frontend/focus_ring_gradient.png"
    "${FRONTEND}/assets/frontend/avatar-default.webp" DESTINATION ui/assets/frontend)
