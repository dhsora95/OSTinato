# Enable fetching third-party GUI and audio playback dependencies
include(FetchContent)

# Disable extra GLFW targets so only the library itself is built
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)

# Fetch GLFW for windowing and input handling
FetchContent_Declare(
    glfw
    URL https://github.com/glfw/glfw/archive/refs/tags/3.4.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Fetch Dear ImGui for the desktop user interface
FetchContent_Declare(
    imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.6.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Fetch miniaudio for cross-platform real-time audio playback
FetchContent_Declare(
    miniaudio
    URL https://github.com/mackron/miniaudio/archive/refs/tags/0.11.21.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Download and configure GLFW, ImGui, and miniaudio
FetchContent_MakeAvailable(glfw imgui miniaudio)

# Locate the system OpenGL library for rendering ImGui
find_package(OpenGL REQUIRED)

# Build the desktop GUI executable including the ImGui sources and backends
add_executable(ost-unpacker MACOSX_BUNDLE
    src/main.cpp
    src/AudioPlayer.cpp
    src/FileDialogs.cpp
    src/ui/MainWindow.cpp
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
)

# Add desktop source, ImGui, and miniaudio header search paths
target_include_directories(ost-unpacker PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
    ${miniaudio_SOURCE_DIR}
)

# Link the core library, GLFW, and OpenGL
target_link_libraries(ost-unpacker PRIVATE
    vgmb_core
    glfw
    OpenGL::GL
)

# Configure platform-specific libraries, DLL copying, and macOS bundle metadata
if(WIN32)
    target_link_libraries(ost-unpacker PRIVATE
        ole32
        shell32
        uuid
    )
    if(VGMB_VORBIS_DLL)
        add_custom_command(TARGET ost-unpacker POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${VGMB_VORBIS_DLL}"
                "$<TARGET_FILE_DIR:ost-unpacker>/libvorbis.dll"
            COMMENT "Copying libvorbis.dll next to ost-unpacker"
        )
    endif()
elseif(APPLE)
    set_target_properties(ost-unpacker PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "OST Unpacker"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.ostunpacker.desktop"
    )
elseif(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(ost-unpacker PRIVATE Threads::Threads dl)
endif()
