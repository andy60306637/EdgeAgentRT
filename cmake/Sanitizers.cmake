# Host-only sanitizer support. TSan/ASan are not expected to run on the Jetson target image.
if(EDGEAGENT_SANITIZER)
    if(NOT EDGEAGENT_SANITIZER MATCHES "^(address|thread|undefined)$")
        message(FATAL_ERROR "EDGEAGENT_SANITIZER must be address, thread or undefined")
    endif()
    message(STATUS "Sanitizer enabled: ${EDGEAGENT_SANITIZER}")
    add_compile_options(-fsanitize=${EDGEAGENT_SANITIZER} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${EDGEAGENT_SANITIZER})
endif()
