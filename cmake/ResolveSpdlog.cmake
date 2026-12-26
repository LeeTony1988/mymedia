if(TARGET mymedia_deps::spdlog)
    return()
endif()

find_package(spdlog CONFIG REQUIRED)
find_package(Threads REQUIRED)

set(_mymedia_spdlog_is_msvc_mismatch FALSE)
if(MINGW AND TARGET spdlog::spdlog)
    foreach(_spdlog_prop IN ITEMS
        IMPORTED_LOCATION_DEBUG
        IMPORTED_LOCATION_RELEASE
        IMPORTED_LOCATION_RELWITHDEBINFO
        IMPORTED_LOCATION_MINSIZEREL
        IMPORTED_LOCATION)
        get_target_property(_spdlog_loc spdlog::spdlog ${_spdlog_prop})
        if(_spdlog_loc AND NOT _spdlog_loc STREQUAL "_spdlog_loc-NOTFOUND")
            # Only flag MSVC static/import .lib binaries; never misclassify MinGW .dll/.dll.a/.a.
            if(_spdlog_loc MATCHES "\\.lib$")
                set(_mymedia_spdlog_is_msvc_mismatch TRUE)
            endif()
        endif()
    endforeach()
endif()

add_library(mymedia_deps::spdlog INTERFACE IMPORTED GLOBAL)

if(_mymedia_spdlog_is_msvc_mismatch)
    get_target_property(_spdlog_inc spdlog::spdlog_header_only INTERFACE_INCLUDE_DIRECTORIES)
    if(NOT _spdlog_inc OR _spdlog_inc STREQUAL "_spdlog_inc-NOTFOUND")
        get_target_property(_spdlog_inc spdlog::spdlog INTERFACE_INCLUDE_DIRECTORIES)
    endif()
    if(NOT _spdlog_inc OR _spdlog_inc STREQUAL "_spdlog_inc-NOTFOUND")
        message(FATAL_ERROR "ResolveSpdlog: header-only fallback could not determine spdlog include directories.")
    endif()

    set(_spdlog_links "Threads::Threads")
    set(_spdlog_defs "")
    get_target_property(_orig_defs spdlog::spdlog INTERFACE_COMPILE_DEFINITIONS)
    if(_orig_defs AND _orig_defs MATCHES "SPDLOG_FMT_EXTERNAL")
        find_package(fmt CONFIG REQUIRED)
        list(APPEND _spdlog_defs "SPDLOG_FMT_EXTERNAL")
        list(APPEND _spdlog_links "fmt::fmt")
    endif()

    message(STATUS "ResolveSpdlog: MinGW detected MSVC spdlog .lib; using header-only includes")
    set_target_properties(mymedia_deps::spdlog PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_spdlog_inc}"
        INTERFACE_LINK_LIBRARIES "${_spdlog_links}"
        INTERFACE_COMPILE_DEFINITIONS "${_spdlog_defs}"
    )
    unset(_orig_defs)
    unset(_spdlog_links)
    unset(_spdlog_defs)
else()
    set_target_properties(mymedia_deps::spdlog PROPERTIES
        INTERFACE_LINK_LIBRARIES "spdlog::spdlog"
    )
endif()

unset(_mymedia_spdlog_is_msvc_mismatch)
unset(_spdlog_prop)
unset(_spdlog_loc)
unset(_spdlog_inc)
