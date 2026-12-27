# Enable downloading third-party dependencies and allow older CMake minimum versions in them
include(FetchContent)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

# Fetch nlohmann_json for reading and writing manifest/workspace JSON
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/archive/refs/tags/v3.11.3.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Fetch miniz for reading and writing ZIP-based .vgmb bundles and archives
FetchContent_Declare(
    miniz
    URL https://github.com/richgel999/miniz/archive/refs/tags/3.0.2.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Fetch and configure tiny-AES-c for decrypting encrypted Wii U disc/archive data
FetchContent_Declare(
    tiny_aes
    GIT_REPOSITORY https://github.com/kokke/tiny-AES-c.git
    GIT_TAG v1.0.0
)
FetchContent_MakeAvailable(tiny_aes)

# Minimal libvgmstream build: disable CLI, player plugins, and external system codecs for now
set(BUILD_CLI OFF CACHE BOOL "" FORCE)
set(BUILD_V123 OFF CACHE BOOL "" FORCE)
set(BUILD_AUDACIOUS OFF CACHE BOOL "" FORCE)
set(BUILD_FB2K OFF CACHE BOOL "" FORCE)
set(BUILD_WINAMP OFF CACHE BOOL "" FORCE)
set(BUILD_XMPLAY OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

set(USE_FFMPEG OFF CACHE BOOL "" FORCE)
set(USE_MPEG OFF CACHE BOOL "" FORCE)
set(USE_VORBIS ON CACHE BOOL "" FORCE)
set(USE_G719 OFF CACHE BOOL "" FORCE)
set(USE_G7221 OFF CACHE BOOL "" FORCE)
set(USE_ATRAC9 OFF CACHE BOOL "" FORCE)
set(USE_CELT OFF CACHE BOOL "" FORCE)
set(USE_SPEEX OFF CACHE BOOL "" FORCE)

# Fetch vgmstream for decoding game audio formats
FetchContent_Declare(
    vgmstream
    URL https://github.com/vgmstream/vgmstream/archive/refs/heads/master.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Tell MSVC whether to target 64-bit or 32-bit when no generator platform is specified
if(MSVC AND NOT CMAKE_GENERATOR_PLATFORM)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(MSVC_MACHINE_TYPE "x64")
    else()
        set(MSVC_MACHINE_TYPE "x86")
    endif()
endif()

# Download and configure json, miniz, and vgmstream
FetchContent_MakeAvailable(nlohmann_json miniz vgmstream)

# Build the shared static library containing all archive, discovery, mixing, and bundling logic
add_library(vgmb_core STATIC
    src/Manifest.cpp
    src/BundleWriter.cpp
    src/BundleReader.cpp
    src/VgmStreamFile.cpp
    src/AudioProber.cpp
    src/CompositeTrackMixer.cpp
    src/CurationSession.cpp
    src/plugins/FolderArchivePlugin.cpp
    src/plugins/ZipArchivePlugin.cpp
    src/plugins/LooseFilesDiscoveryPlugin.cpp
    src/plugins/WiiUArchivePlugin.cpp
    src/plugins/CpkArchivePlugin.cpp
    src/plugins/WwiseContainerArchivePlugin.cpp
    src/plugins/NestedContainerArchive.cpp
    src/plugins/WwiseHircParser.cpp
    src/plugins/WwiseDiscoveryPlugin.cpp
    ${tiny_aes_SOURCE_DIR}/aes.c
)

# Add private include paths for tiny-AES-c and vgmstream internals
target_include_directories(vgmb_core PRIVATE
    ${tiny_aes_SOURCE_DIR}
    ${vgmstream_SOURCE_DIR}/src
)

# Expose vgmb public headers to consumers of this library
target_include_directories(vgmb_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Link JSON, ZIP, and audio decoding dependencies
target_link_libraries(vgmb_core PUBLIC
    nlohmann_json::nlohmann_json
    miniz
    libvgmstream
)

# Link Vorbis differently on Windows (bundled prebuilt DLL/lib) vs. Unix (system libraries)
if(WIN32)
    add_dependencies(vgmb_core libvorbis)
    target_link_libraries(vgmb_core PUBLIC ${vgmstream_BINARY_DIR}/ext_libs/libvorbis.lib)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(VGMB_VORBIS_DLL "${vgmstream_SOURCE_DIR}/ext_libs/dll-x64/libvorbis.dll" CACHE INTERNAL "")
    else()
        set(VGMB_VORBIS_DLL "${vgmstream_SOURCE_DIR}/ext_libs/libvorbis.dll" CACHE INTERNAL "")
    endif()
else()
    target_link_libraries(vgmb_core PUBLIC vorbisfile vorbis ogg m)
endif()