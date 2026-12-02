# edgeagent-simapp: simulated product application (docs/design/sim-product-app.md).
# Needs log4cplus, GStreamer and OpenSSL; skipped with a message when they are missing,
# so a host without them still builds the agent.

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(SIMAPP_LOG4CPLUS QUIET IMPORTED_TARGET log4cplus)
    pkg_check_modules(SIMAPP_GST QUIET IMPORTED_TARGET gstreamer-1.0)
endif()
find_package(OpenSSL QUIET)

if(NOT (SIMAPP_LOG4CPLUS_FOUND AND SIMAPP_GST_FOUND AND OPENSSL_FOUND))
    message(STATUS "edgeagent-simapp: skipped (needs log4cplus, gstreamer-1.0 and OpenSSL)")
    set(EDGEAGENT_SIMAPP_BUILT OFF PARENT_SCOPE)
    return()
endif()
set(EDGEAGENT_SIMAPP_BUILT ON PARENT_SCOPE)

# Parts without GStreamer or sockets, shared with the unit tests.
add_library(simapp_core STATIC
    src/config.cpp
    src/scenario.cpp
    src/http.cpp)
target_include_directories(simapp_core PUBLIC include)
edgeagent_set_warnings(simapp_core)

add_executable(edgeagent-simapp
    src/main.cpp
    src/log.cpp
    src/faults.cpp
    src/video.cpp
    src/net.cpp
    src/init.cpp
    src/health.cpp)
target_link_libraries(edgeagent-simapp PRIVATE simapp_core PkgConfig::SIMAPP_LOG4CPLUS PkgConfig::SIMAPP_GST
                                               OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
edgeagent_set_warnings(edgeagent-simapp)
# GLib/GStreamer and OpenSSL macros expand to C casts in our code.
set_source_files_properties(src/video.cpp src/net.cpp src/main.cpp PROPERTIES
    COMPILE_OPTIONS "-Wno-old-style-cast;-Wno-cast-align")

install(TARGETS edgeagent-simapp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT simapp)
install(FILES etc/app.conf etc/log4cplus.properties.example
        DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/edgeagent-simapp COMPONENT simapp)
install(FILES deploy/edgeagent-simapp.service
        DESTINATION ${EDGEAGENT_SYSTEMD_UNITDIR} COMPONENT simapp)
install(PROGRAMS deploy/edgeagent-simapp-tls-init RENAME tls-init
        DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/edgeagent-simapp COMPONENT simapp)
install(FILES deploy/10-sim0.netdev deploy/10-sim0.network
        DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/systemd/network COMPONENT simapp)
