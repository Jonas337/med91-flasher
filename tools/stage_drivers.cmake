# Stages optional Windows offline driver repair assets beside med91-flasher.exe.
# Local dev builds succeed cleanly when openport-winusb-setup.exe is not present.

if(NOT DEFINED SRC_DIR OR NOT DEFINED DST_DIR)
    message(FATAL_ERROR "stage_drivers.cmake requires -DSRC_DIR=<path> and -DDST_DIR=<path>")
endif()

set(_installer "${SRC_DIR}/openport-winusb-setup.exe")
if(NOT EXISTS "${_installer}")
    return()
endif()

file(MAKE_DIRECTORY "${DST_DIR}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_installer}" "${DST_DIR}/openport-winusb-setup.exe"
    RESULT_VARIABLE _copy_rc
)
if(NOT _copy_rc EQUAL 0)
    message(FATAL_ERROR "Failed to stage ${_installer} into ${DST_DIR}")
endif()

set(_license "${SRC_DIR}/LICENSE")
if(EXISTS "${_license}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_license}" "${DST_DIR}/LICENSE"
        RESULT_VARIABLE _lic_rc
    )
    if(NOT _lic_rc EQUAL 0)
        message(FATAL_ERROR "Failed to stage ${_license} into ${DST_DIR}")
    endif()
else()
    message(WARNING "Staged openport-winusb-setup.exe without MIT LICENSE (expected at ${_license})")
endif()
