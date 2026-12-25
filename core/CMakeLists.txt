# A clock before the build cannot be right (probe_time). Honours SOURCE_DATE_EPOCH (reproducible builds).
string(TIMESTAMP EDGEAGENT_BUILD_EPOCH "%s" UTC)
configure_file(include/edgeagent/version.hpp.in
               ${CMAKE_CURRENT_BINARY_DIR}/generated/edgeagent/version.hpp @ONLY)

# Core library: modules (event/, scheduler/, ipc/, ...) are added here as they are implemented.
add_library(edgeagent_core
    src/version.cpp
    src/json_writer.cpp
    src/json.cpp
    resource/src/procfs.cpp
    resource/src/snapshot.cpp
    resource/src/usual_rss.cpp
    event/src/event_queue.cpp
    ipc/src/frame.cpp
    ipc/src/cancel.cpp
    ipc/src/worker.cpp
    policy/src/proposal_policy.cpp
    policy/src/grounding.cpp
    scheduler/src/task_runner.cpp
    scheduler/src/investigation_runner.cpp
    investigate/src/probes.cpp
    investigate/src/appconf.cpp
    investigate/src/assess.cpp
    investigate/src/applog.cpp
    investigate/src/connwatch.cpp
    investigate/src/sha256.cpp
    investigate/src/unitconfig.cpp
    runtime/src/detectors.cpp
    runtime/src/health.cpp
    runtime/src/agent.cpp
    runtime/src/daemon.cpp
    runtime/src/service_watch.cpp
    runtime/src/notify.cpp
    runtime/src/model_lifecycle.cpp
    recovery/src/recovery.cpp
    recovery/src/approval.cpp
    netcap/src/pcap.cpp
    netcap/src/conntrace.cpp
    netcap/src/capture_dir.cpp
    logbase/src/logbase.cpp
    history/src/history.cpp
    telemetry/src/telemetry.cpp
    ${PROJECT_SOURCE_DIR}/tools/registry/src/registry.cpp)
target_include_directories(edgeagent_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/resource/include
        ${CMAKE_CURRENT_SOURCE_DIR}/event/include
        ${CMAKE_CURRENT_SOURCE_DIR}/ipc/include
        ${CMAKE_CURRENT_SOURCE_DIR}/policy/include
        ${CMAKE_CURRENT_SOURCE_DIR}/scheduler/include
        ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include
        ${CMAKE_CURRENT_SOURCE_DIR}/recovery/include
        ${CMAKE_CURRENT_SOURCE_DIR}/netcap/include
        ${CMAKE_CURRENT_SOURCE_DIR}/logbase/include
        ${CMAKE_CURRENT_SOURCE_DIR}/investigate/include
        ${CMAKE_CURRENT_SOURCE_DIR}/history/include
        ${CMAKE_CURRENT_SOURCE_DIR}/telemetry/include
        ${PROJECT_SOURCE_DIR}/tools/registry/include
        ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(edgeagent_core PUBLIC Threads::Threads SQLite::SQLite3)
edgeagent_set_warnings(edgeagent_core)

add_executable(agentd agentd/main.cpp)
target_link_libraries(agentd PRIVATE edgeagent_core)
edgeagent_set_warnings(agentd)

# The operator's approval client (ADR-22).
add_executable(edgeagent-ctl agentd/ctl_main.cpp)
target_link_libraries(edgeagent-ctl PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-ctl)

install(TARGETS agentd edgeagent-ctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime)
