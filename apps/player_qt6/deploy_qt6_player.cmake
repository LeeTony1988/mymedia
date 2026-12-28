cmake_minimum_required(VERSION 3.28)

get_filename_component(_dest "${EXECUTABLE}" DIRECTORY)
# Match all plugins and QML modules to the Qt build used by the executable.
set(_runtime --compiler-runtime)
set(_configuration --release)
if(QT_CORE MATCHES "Cored[.]dll$")
    set(_configuration --debug)
endif()
if(MINGW_BIN)
    set(_runtime --no-compiler-runtime)
endif()
if(MINGW_BIN AND _configuration STREQUAL "--debug")
    # MinGW windeployqt cannot distinguish Qt's debug plugins via the MSVC CRT.
    # Deploy matching debug binaries directly, including dynamically loaded styles.
    get_filename_component(_qt "${QT_BIN}" DIRECTORY)
    foreach(_lib IN ITEMS Core Gui Network OpenGL Qml QmlModels QmlWorkerScript
            Quick QuickTemplates2 QuickControls2 QuickControls2Impl QuickLayouts
            QuickDialogs2 QuickDialogs2QuickImpl QuickDialogs2Utils Svg ShaderTools)
        set(_dll "${QT_BIN}/Qt6${_lib}d.dll")
        if(NOT EXISTS "${_dll}")
            message(FATAL_ERROR "Missing Qt debug runtime DLL: ${_dll}")
        endif()
        file(COPY "${_dll}" DESTINATION "${_dest}")
    endforeach()
    file(GLOB _additional "${QT_BIN}/Qt6QuickControls2*d.dll"
        "${QT_BIN}/Qt6QuickNativeStyled.dll" "${QT_BIN}/Qt6QuickEffectsd.dll"
        "${QT_BIN}/Qt6QuickShapesd.dll" "${QT_BIN}/Qt6QmlMetad.dll"
        "${QT_BIN}/Qt6QmlCored.dll" "${QT_BIN}/Qt6LabsFolderListModeld.dll"
        "${QT_BIN}/dxcompiler.dll" "${QT_BIN}/dxil.dll" "${QT_BIN}/opengl32sw.dll")
    file(COPY ${_additional} DESTINATION "${_dest}")
    foreach(_plugin IN ITEMS platforms imageformats iconengines)
        file(COPY "${_qt}/plugins/${_plugin}" DESTINATION "${_dest}"
            FILES_MATCHING PATTERN "*d.dll"
            PATTERN "qdirect2d.dll" EXCLUDE)
    endforeach()
    foreach(_module IN ITEMS QtQuick QtQml QML Qt/labs/folderlistmodel)
        get_filename_component(_parent "${_module}" DIRECTORY)
        file(COPY "${_qt}/qml/${_module}" DESTINATION "${_dest}/qml/${_parent}"
            PATTERN "tooling" EXCLUDE REGEX "[^d][.]dll$" EXCLUDE)
    endforeach()
else()
    execute_process(
        COMMAND "${QT_BIN}/windeployqt.exe" --qmldir "${QML_DIR}" --no-translations
            ${_configuration} ${_runtime} --verbose 0 "${EXECUTABLE}"
        COMMAND_ERROR_IS_FATAL ANY
    )
endif()

file(MAKE_DIRECTORY "${_dest}/translations")
file(COPY "${QM_FILE}" DESTINATION "${_dest}/translations")
file(TO_CMAKE_PATH "${FFMPEG_BIN}" _ffmpeg_bin)
file(GLOB _runtime_files "${_ffmpeg_bin}/*.dll")
if(NOT _runtime_files)
    message(FATAL_ERROR "Missing FFmpeg runtime DLLs in ${_ffmpeg_bin}")
endif()
set(_normalized_runtime_files)
foreach(_file IN LISTS _runtime_files)
    file(TO_CMAKE_PATH "${_file}" _normalized)
    list(APPEND _normalized_runtime_files "${_normalized}")
endforeach()
set(_runtime_files "${_normalized_runtime_files}")
# Prefer the selected SDL package over other copies bundled with FFmpeg.
list(FILTER _runtime_files EXCLUDE REGEX "/[sS][dD][lL]2\\.[dD][lL][lL]$")
list(APPEND _runtime_files "${SDL_DLL}")
if(SHARED)
    list(APPEND _runtime_files "${BASE_DLL}" "${ENGINE_DLL}" "${AUDIO_DLL}")
    if(PROTOCOL_DLL)
        list(APPEND _runtime_files "${PROTOCOL_DLL}")
    endif()
endif()
if(MINGW_BIN)
    foreach(_dll IN ITEMS libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll)
        list(APPEND _runtime_files "${MINGW_BIN}/${_dll}")
    endforeach()
endif()
foreach(_file IN LISTS _runtime_files)
    get_filename_component(_name "${_file}" NAME)
    file(COPY_FILE "${_file}" "${_dest}/${_name}" ONLY_IF_DIFFERENT)
endforeach()

file(WRITE "${_dest}/qt.conf"
    "[Paths]\nPrefix=.\nPlugins=.\nQmlImports=qml\nTranslations=translations\n")
