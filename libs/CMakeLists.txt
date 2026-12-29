include(GenerateExportHeader)

function(mymedia_library module)
    set(target mymedia_${module})
    if(MYMEDIA_BUILD_SHARED)
        add_library(${target} SHARED ${ARGN})
    else()
        add_library(${target} STATIC ${ARGN})
    endif()
    add_library(mymedia::${module} ALIAS ${target})
    set_target_properties(${target} PROPERTIES
        PREFIX ""
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    string(TOUPPER "${target}" api)
    if(NOT MYMEDIA_BUILD_SHARED)
        target_compile_definitions(${target} PUBLIC ${api}_STATIC_DEFINE)
    endif()
    generate_export_header(${target}
        EXPORT_MACRO_NAME ${api}_API
        EXPORT_FILE_NAME "${CMAKE_CURRENT_BINARY_DIR}/include/mymedia/${module}/${module}_exports.h")
    target_include_directories(${target} PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_BINARY_DIR}/include")
endfunction()

add_subdirectory(base)
add_subdirectory(engine)
if(MYMEDIA_BUILD_PROTOCOL)
    add_subdirectory(protocol)
endif()

add_subdirectory(backends)
