# =============================================================================
# download.cmake -- a download without curl (the launcher, launcher/update.cpp)
# =============================================================================
# Some Linux desktops come without the curl program (Ubuntu's does), and the
# launcher could then never fetch an update. The build kit's CMake has the same
# library built in, certificate checks included:
#   cmake -DURL=<address> -DFILE=<file> -P tools/download.cmake
#   cmake -DURL=<address> -P tools/download.cmake      prints it instead
# =============================================================================
cmake_minimum_required(VERSION 3.25)
set(target "${FILE}")
if(NOT target)
    string(RANDOM LENGTH 12 name)
    if(DEFINED ENV{TMPDIR})
        set(target "$ENV{TMPDIR}/mor-${name}")
    else()
        set(target "/tmp/mor-${name}")
    endif()
endif()
foreach(try RANGE 2)
    # (INACTIVITY_TIMEOUT, no total limit: a slow line may take its time.)
    file(DOWNLOAD "${URL}" "${target}" TLS_VERIFY ON INACTIVITY_TIMEOUT 20 STATUS status)
    list(GET status 0 code)
    if(code EQUAL 0)
        break()
    endif()
endforeach()
if(NOT code EQUAL 0)
    file(REMOVE "${target}")
    message(FATAL_ERROR "Couldn't download ${URL}: ${status}")
endif()
if(NOT FILE)
    execute_process(COMMAND ${CMAKE_COMMAND} -E cat "${target}")
    file(REMOVE "${target}")
endif()
