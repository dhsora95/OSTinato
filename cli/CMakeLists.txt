# Build the command-line batch packer executable and link it against vgmb_core
add_executable(vgmb_cli main.cpp)
target_link_libraries(vgmb_cli PRIVATE vgmb_core)

# Copy the bundled libvorbis.dll next to the built Windows executable so it runs standalone
if(WIN32 AND VGMB_VORBIS_DLL)
    add_custom_command(TARGET vgmb_cli POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${VGMB_VORBIS_DLL}"
            "$<TARGET_FILE_DIR:vgmb_cli>/libvorbis.dll"
        COMMENT "Copying libvorbis.dll next to vgmb_cli"
    )
endif()