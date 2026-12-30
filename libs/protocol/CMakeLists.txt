mymedia_library(protocol
    src/url_parser.cpp
    src/sps_parser.cpp
    src/io_context_pool.cpp
    src/flv_parser.cpp
    src/amf0.cpp
    src/rtmp_chunk.cpp
    src/rtsp_rtp_parser.cpp
    src/mpeg_ts_demuxer.cpp
    src/digest_auth.cpp
    src/async_client_source.cpp
    src/http_flv_client_source.cpp
    src/rtmp_client_source.cpp
    src/rtsp_client_source.cpp
    src/protocol_source_factory.cpp)

if(MYMEDIA_BOOST_ROOT)
    file(GLOB _boost_dirs LIST_DIRECTORIES true "${MYMEDIA_BOOST_ROOT}/include/boost-*")
    find_path(MYMEDIA_ASIO_INCLUDE_DIR boost/asio.hpp
        HINTS "${MYMEDIA_BOOST_ROOT}/include/boost-1_87" ${_boost_dirs}
              "${MYMEDIA_BOOST_ROOT}/include" "${MYMEDIA_BOOST_ROOT}" NO_DEFAULT_PATH NO_CACHE)
endif()
if(NOT MYMEDIA_ASIO_INCLUDE_DIR)
    find_package(Boost CONFIG QUIET COMPONENTS headers)
    find_path(MYMEDIA_ASIO_INCLUDE_DIR boost/asio.hpp HINTS ${Boost_INCLUDE_DIRS} REQUIRED NO_CACHE)
endif()
target_include_directories(mymedia_protocol SYSTEM PRIVATE "${MYMEDIA_ASIO_INCLUDE_DIR}")
target_link_libraries(mymedia_protocol PUBLIC mymedia::base mymedia::engine)
target_compile_definitions(mymedia_protocol PRIVATE
    BOOST_ASIO_NO_DEPRECATED BOOST_ERROR_CODE_HEADER_ONLY BOOST_SYSTEM_NO_LIB
    BOOST_DATE_TIME_NO_LIB BOOST_REGEX_NO_LIB BOOST_ALL_NO_LIB)
if(WIN32)
    target_compile_definitions(mymedia_protocol PRIVATE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
    if(MINGW)
        # Use Asio's nonblocking socket reactor without an auxiliary IOCP
        # timer thread on MinGW. Timers run on the shared worker pool.
        target_compile_definitions(mymedia_protocol PRIVATE BOOST_ASIO_DISABLE_IOCP FD_SETSIZE=1024)
    endif()
    target_link_libraries(mymedia_protocol PRIVATE ws2_32 mswsock)
endif()
