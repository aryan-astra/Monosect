# The portable build never links or loads the updater.
if (NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|x64)$")
    message(FATAL_ERROR "The MonoSect installer requires Windows x64")
endif ()
set(MONOSECT_VELOPACK_ARCHIVE "" CACHE FILEPATH "Local copy of velopack_libc_1.2.161.zip")
set(sdk "${CMAKE_CURRENT_BINARY_DIR}/_deps/velopack-1.2.161")
set(archive "${MONOSECT_VELOPACK_ARCHIVE}")
set(digest 31de8f2cf05a47bd5328a9f98b0c41aec1582156f6075f1058b26941f7f17c20)
if (NOT archive)
    set(archive "${sdk}/velopack_libc_1.2.161.zip")
    file(MAKE_DIRECTORY "${sdk}")
    file(DOWNLOAD "https://github.com/velopack/velopack/releases/download/1.2.161/velopack_libc_1.2.161.zip"
        "${archive}" EXPECTED_HASH "SHA256=${digest}" TLS_VERIFY ON TIMEOUT 180)
else ()
    file(SHA256 "${archive}" actual)
    if (NOT actual STREQUAL digest)
        message(FATAL_ERROR "Velopack SDK SHA-256 mismatch")
    endif ()
endif ()
set(dll "lib/velopack_libc_win_x64_msvc.dll")
file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${sdk}"
    PATTERNS include/Velopack.h "${dll}" "${dll}.lib")
add_library(velopack INTERFACE)
target_include_directories(velopack INTERFACE "${sdk}/include")
target_link_libraries(velopack INTERFACE "${sdk}/${dll}.lib")
target_compile_definitions(velopack INTERFACE MONOSECT_VELOPACK=1)
target_link_libraries(MonosectInstalled PRIVATE velopack)
add_custom_target(velopack_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MonosectInstalled>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${sdk}/${dll}" "$<TARGET_FILE_DIR:MonosectInstalled>/velopack_libc.dll" VERBATIM)
add_dependencies(MonosectInstalled velopack_runtime)
