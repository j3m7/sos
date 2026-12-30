# The files of Lua that SOS compiles from its own: made from the upstream file with this SHA-256, so a
# Lua update that changes one stops the build until SOS's file has been brought up to it. Included by the
# firmware's CMakeLists.txt and by tests/CMakeLists.txt.

function(sos_check_lua_file file sha256 how)
    file(SHA256 ${LUA_ROOT}/${file} have)
    if (NOT have STREQUAL sha256)
        message(FATAL_ERROR "${LUA_ROOT}/${file} is not the one SOS's was made from. ${how} Then record "
            "the new SHA-256 (sha256sum ${LUA_ROOT}/${file}) in cmake/lua-copies.cmake.")
    endif()
endfunction()

function(sos_check_lua_copies)
    # A copy with a stop check in the pattern matcher (#483).
    sos_check_lua_file(lstrlib.c a8de67c6e3dfb773fdc0a599f887f559864a7061c1e633ec48a4e093fbd5dd72
        "Make the copy again: cp it to src/lua/lstrlib_sos.c, apply src/lua/patches/lstrlib-tick.patch by hand (patch -p0 or an editor), and regenerate the patch with diff -u.")
    # require and the table `package`, without the loaders of files and C libraries.
    sos_check_lua_file(loadlib.c 234e1f3495fe86344ad9e3014b05f4f5a7b9e57370062c01c6b415add7efd9e9
        "Read what changed in findloader(), ll_require(), searcher_preload() and luaopen_package(), and bring src/lua/lua_package.c up to it.")
endfunction()
