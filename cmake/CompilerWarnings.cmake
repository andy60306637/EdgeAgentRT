# Common warning set applied per target via edgeagent_set_warnings(<target>).
function(edgeagent_set_warnings target)
    target_compile_options(${target} PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
        -Wnon-virtual-dtor -Wold-style-cast -Wcast-align -Wnull-dereference
        -Wdouble-promotion -Wformat=2)
    if(EDGEAGENT_WARNINGS_AS_ERRORS)
        target_compile_options(${target} PRIVATE -Werror)
    endif()
endfunction()
