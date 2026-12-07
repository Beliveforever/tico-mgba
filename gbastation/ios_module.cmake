function(woplay_link_ios target)
    find_package(SDL2 CONFIG REQUIRED)
    find_package(OpenSSL REQUIRED)
    include(FetchContent)
    FetchContent_Declare(woplay_mixer GIT_REPOSITORY https://github.com/libsdl-org/SDL_mixer.git
        GIT_TAG 10e46b2ffe798159e6c5d386bfc63364cd155b93 GIT_SUBMODULES "")
    FetchContent_Declare(woplay_archive GIT_REPOSITORY https://github.com/libarchive/libarchive.git
        GIT_TAG 4a5944b726d24c8e86589ad09cef958c6f1a6e9c GIT_SUBMODULES "")
    foreach(feature IN ITEMS FLAC GME MOD MP3 MIDI OPUS WAVPACK VORBIS CMD SAMPLES INSTALL)
        set(SDL2MIXER_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()
    foreach(feature IN ITEMS TEST INSTALL BZip2 LIBXML2 EXPAT OPENSSL NETTLE CNG LIBB2 LZ4 ZSTD TAR CPIO CAT UNZIP)
        set(ENABLE_${feature} OFF CACHE BOOL "" FORCE)
    endforeach()
    FetchContent_MakeAvailable(woplay_mixer woplay_archive)
    target_include_directories(${target} PRIVATE "${WOPLAY_IOS_DEPS}/include" "${FRONTEND}/third_party/curl/include")
    target_compile_definitions(${target} PRIVATE VK_NO_PROTOTYPES WOPLAY_MOLTENVK="MoltenVK.framework/MoltenVK")
    target_link_libraries(${target} PRIVATE SDL2::SDL2 SDL2_mixer::SDL2_mixer-static archive_static
        "${WOPLAY_IOS_CURL}" "${WOPLAY_IOS_DEPS}/lib/libsodium.a" OpenSSL::SSL OpenSSL::Crypto
        "-framework Security" "-framework CoreFoundation" "-framework SystemConfiguration" z)
    install(TARGETS ${target} FRAMEWORK DESTINATION Frameworks)
endfunction()
