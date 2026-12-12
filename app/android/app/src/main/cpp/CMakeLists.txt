# Builds libsocket_hook.so, the LD_PRELOAD path redirect, from app/assets/socket_hook.c.
# Built with the APK so the shipped binary always matches its source (see COMPLIANCE.md).
cmake_minimum_required(VERSION 3.22.1)
project(fakelinux_native C)

get_filename_component(APP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." REALPATH)
set(HOOK_SOURCE "${APP_DIR}/assets/socket_hook.c")

add_library(socket_hook SHARED "${HOOK_SOURCE}")
set_target_properties(socket_hook PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_options(socket_hook PRIVATE -O2 -U_FORTIFY_SOURCE -Wall -Wextra -fvisibility=hidden)
target_link_libraries(socket_hook PRIVATE dl log)
# Reproducible output: no build paths or timestamps in the binary.
target_compile_options(socket_hook PRIVATE "-ffile-prefix-map=${APP_DIR}=.")
target_link_options(socket_hook PRIVATE -Wl,--build-id=sha1)
