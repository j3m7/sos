# MicroPython (lib/micropython, a copy: SOS-CHANGES.md there) with SOS's configuration
# (src/python/mpconfigport.h), for the host tests and for a firmware with SOS_FEATURE_PYTHON
# (docs/design/micropython.md §4).
#
#   sos_add_micropython(<target>)      a static library: the interpreter, src/python/py_run.c and py_complete.c
#   sos_add_python_sos(<user> <target> [<file>...])
#                                      `import sos` (src/python/py_sos.c), open() and `os` (py_files.c), input
#                                      and `time` (py_io.c), in what links the library: they need SOS's
#                                      headers, which the library is built without. Or other files that define
#                                      the same (tests/py_no_*.c); every user needs them all.
#
# Upstream generates headers from its sources and the configuration (py/mkrules.cmake) into
# ${CMAKE_BINARY_DIR}/genhdr, so one build directory holds one such library.

function(sos_add_micropython target)
    get_filename_component(root ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.. ABSOLUTE)
    set(MICROPY_DIR ${root}/lib/micropython)
    set(MICROPY_TARGET ${target})
    include(${MICROPY_DIR}/py/py.cmake)
    set(modules)
    foreach(m modbinascii modheapq modjson modrandom modre)
        list(APPEND modules ${MICROPY_DIR}/extmod/${m}.c)
    endforeach()
    set(port ${root}/src/python/py_run.c ${root}/src/python/py_complete.c)
    set(MICROPY_SOURCE_QSTR ${MICROPY_SOURCE_PY} ${modules} ${port} ${root}/src/python/py_sos.c
        ${root}/src/python/py_files.c ${root}/src/python/py_io.c)
    set(MICROPY_QSTRDEFS_PORT)

    set(upstream ${MICROPY_SOURCE_PY} ${modules} ${MICROPY_DIR}/shared/runtime/gchelper_generic.c)
    add_library(${target} STATIC ${upstream} ${port})
    set(inc ${root}/src/python ${MICROPY_DIR} ${CMAKE_BINARY_DIR})
    target_include_directories(${target} PRIVATE ${root}/src)
    target_include_directories(${target} SYSTEM PRIVATE ${inc})     # no warnings from its headers
    # Given here, since the target's own have generator expressions the rules can't take.
    set(MICROPY_CPP_FLAGS -I${root}/src)
    if (PICO_ON_DEVICE)                     # its few variables go into core 1's section (mpconfigport.h)
        target_compile_definitions(${target} PRIVATE PICO_ON_DEVICE=1)
        target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections -Os)
        list(APPEND MICROPY_CPP_FLAGS -DPICO_ON_DEVICE=1)
    endif()
    foreach(i ${inc})
        list(APPEND MICROPY_CPP_FLAGS -I${i})
    endforeach()
    include(${MICROPY_DIR}/py/mkrules.cmake)
    # Upstream's rules make the names again when a source changes, but not the configuration.
    add_custom_command(OUTPUT ${MICROPY_QSTRDEFS_LAST} APPEND
        DEPENDS ${root}/src/python/mpconfigport.h ${root}/src/python/mphalport.h)

    # For tools/tidy.sh, which reads sources without building them.
    add_custom_target(micropython_headers DEPENDS ${MICROPY_QSTRDEFS_GENERATED}
        ${MICROPY_MODULEDEFS} ${MICROPY_ROOT_POINTERS})

    # Upstream's code isn't SOS's to warn about.
    set_source_files_properties(${upstream} PROPERTIES COMPILE_OPTIONS -w)
    # About what its macros for objects and types expand to.
    set_source_files_properties(${port} PROPERTIES COMPILE_OPTIONS -Wno-cast-qual)
endfunction()

function(sos_add_python_sos user library)
    get_filename_component(root ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.. ABSOLUTE)
    set(file ${root}/src/python/py_sos.c ${root}/src/python/py_files.c ${root}/src/python/py_io.c)
    if (ARGC GREATER 2)
        set(file ${ARGN})
    endif()
    target_sources(${user} PRIVATE ${file})
    # The two warnings are about what upstream's macros for tables and functions expand to.
    set_source_files_properties(${file} PROPERTIES COMPILE_OPTIONS
        "-isystem;${root}/src/python;-isystem;${root}/lib/micropython;-isystem;${CMAKE_BINARY_DIR};-Wno-vla;-Wno-cast-qual")
    add_dependencies(${user} ${library})    # its generated headers
endfunction()
