cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(FLIC_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_flic.c
        ${CMAKE_CURRENT_SOURCE_DIR}/flic.c
)

# No third-party archive: the decoder is in flic.c.
SET(FLIC_LIBS)

SET(FLIC_INC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(flic
        "${FLIC_SRC}"
        "${FLIC_LIBS}"
        []
        ""
        "${FLIC_INC}"
        ""
        "1")
