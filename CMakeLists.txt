cmake_minimum_required(VERSION 3.16)

project(EdgeAgentRT
    VERSION 0.0.1
    DESCRIPTION "Event-driven embedded AI agent runtime for Jetson Orin Nano"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(EDGEAGENT_BUILD_TESTS "Build unit tests" ON)
option(EDGEAGENT_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(EDGEAGENT_SANITIZER "" CACHE STRING "Sanitizer for host builds: '', address, thread, undefined")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(Sanitizers)
include(GNUInstallDirs)

find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)  # task history (T08)

set(EDGEAGENT_SYSTEMD_UNITDIR "lib/systemd/system" CACHE PATH "systemd system unit directory")

add_subdirectory(core)
add_subdirectory(tools)
add_subdirectory(actions)

option(EDGEAGENT_BUILD_SIMAPP "Build edgeagent-simapp (needs log4cplus, GStreamer, OpenSSL)" ON)
set(EDGEAGENT_SIMAPP_BUILT OFF)
if(EDGEAGENT_BUILD_SIMAPP)
    add_subdirectory(applications/simapp)
endif()

if(EDGEAGENT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/unit)
endif()

install(FILES deploy/systemd/agentd.service deploy/systemd/edgeagent-helper.service
              deploy/systemd/edgeagent-llm.service deploy/systemd/edgeagent-capture.service
        DESTINATION ${EDGEAGENT_SYSTEMD_UNITDIR}
        COMPONENT runtime)
install(DIRECTORY schemas/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/edgeagentrt/schemas
        COMPONENT runtime)
