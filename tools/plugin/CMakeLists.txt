# The probe plugin: see probe_plugin.c.
enable_language(C)
add_library(ge_probe_plugin MODULE probe_plugin.c)
target_include_directories(ge_probe_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
set_target_properties(ge_probe_plugin PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    PREFIX ""
    OUTPUT_NAME probe
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/mods/probe/plugin"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/mods/probe/plugin")
if(WIN32)
    target_link_libraries(ge_probe_plugin PRIVATE ws2_32)
else()
    target_link_libraries(ge_probe_plugin PRIVATE pthread)
endif()
