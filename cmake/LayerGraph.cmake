# Parses design/contracts/layers.txt -- the single declarative module graph (SR-LAYER-GRAPH).
#
# 09 s2: "one CMake add_library(<module> STATIC ...) per row of contracts/layers.txt, with
# target_link_libraries generated FROM that file. This is what makes layer-check mechanical rather
# than aspirational: an out-of-set dependency is a link error."
#
# Nothing here hardcodes a module name or an edge. Widening an allowed set means editing layers.txt,
# whose hash is pinned (layer-graph-pinned) and whose change is a design change (13 s7).

function(echo_read_layer_graph LAYERS_FILE OUT_MODULES)
    # file(STRINGS) extracts printable-ASCII runs, so it splits layers.txt's header comment at its
    # non-ASCII characters and hands back fragments that look like malformed module rows. Read the
    # bytes and split on newlines instead.
    file(READ "${LAYERS_FILE}" raw)
    string(REPLACE "\r\n" "\n" raw "${raw}")
    string(REPLACE ";" "\\;" raw "${raw}")
    string(REPLACE "\n" ";" lines "${raw}")
    set(modules "")
    foreach(line IN LISTS lines)
        string(STRIP "${line}" line)
        if(line STREQUAL "" OR line MATCHES "^#" OR line MATCHES "^!forbid")
            continue()
        endif()
        string(REGEX REPLACE "#.*" "" line "${line}")
        string(STRIP "${line}" line)
        if(NOT line MATCHES "^([A-Za-z0-9_-]+)[ \t]*:[ \t]*(.*)$")
            message(FATAL_ERROR "layers.txt: unparsable row '${line}'")
        endif()
        set(module "${CMAKE_MATCH_1}")
        set(rhs "${CMAKE_MATCH_2}")
        set(deps "")
        if(NOT rhs STREQUAL "-")
            string(REPLACE "," ";" raw "${rhs}")
            foreach(dep IN LISTS raw)
                string(STRIP "${dep}" dep)
                if(NOT dep STREQUAL "")
                    list(APPEND deps "${dep}")
                endif()
            endforeach()
        endif()
        list(APPEND modules "${module}")
        set(ECHO_DEPS_${module} "${deps}" PARENT_SCOPE)
    endforeach()
    if(modules STREQUAL "")
        message(FATAL_ERROR "layers.txt: no module rows parsed -- the parser or the file is wrong")
    endif()
    set(${OUT_MODULES} "${modules}" PARENT_SCOPE)
endfunction()
