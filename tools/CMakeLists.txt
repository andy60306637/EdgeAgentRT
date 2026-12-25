# Read-only system tools. The static typed tool registry (tools/registry) is added in M2.

add_executable(edgeagent-snapshot system/snapshot_main.cpp)
target_link_libraries(edgeagent-snapshot PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-snapshot)

install(TARGETS edgeagent-snapshot RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime)

# Fault-injection test service for the F01-F03/F12 evaluation (plan §7). Built
# (also by the Yocto recipe, so it exists for aarch64) but deliberately not installed.
add_executable(demo-worker fault_injection/demo_worker.cpp)
target_link_libraries(demo-worker PRIVATE Threads::Threads)
edgeagent_set_warnings(demo-worker)

# S1 (telemetry data set): an ordinary service that turns bad on a signal. Built, not installed.
add_executable(episode-worker fault_injection/episode_worker.cpp)
target_link_libraries(episode-worker PRIVATE Threads::Threads)
edgeagent_set_warnings(episode-worker)

# F14: connection timeline from capture files (no privileges, no libpcap).
add_executable(edgeagent-conntrace capture/conntrace_main.cpp)
target_link_libraries(edgeagent-conntrace PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-conntrace)
install(TARGETS edgeagent-conntrace RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime)

# F14: header-only capture daemon (CAP_NET_RAW only). Needs libpcap; skipped without it.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(EDGEAGENT_PCAP QUIET IMPORTED_TARGET libpcap)
endif()
if(EDGEAGENT_PCAP_FOUND)
    add_executable(edgeagent-capture capture/capture_main.cpp)
    target_link_libraries(edgeagent-capture PRIVATE edgeagent_core PkgConfig::EDGEAGENT_PCAP)
    edgeagent_set_warnings(edgeagent-capture)
    set_source_files_properties(capture/capture_main.cpp PROPERTIES COMPILE_OPTIONS "-Wno-old-style-cast")
    install(TARGETS edgeagent-capture RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT runtime)
else()
    message(STATUS "edgeagent-capture: skipped (needs libpcap)")
endif()

# F13: learn an application's normal log and check a run against it.
add_executable(edgeagent-logbase logbase/logbase_main.cpp)
target_link_libraries(edgeagent-logbase PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-logbase)
install(TARGETS edgeagent-logbase RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime)

# C1 model-3b arm: replay recorded tasks through agentd's assessment step (evaluation only,
# not installed).
add_executable(edgeagent-c1-replay eval/c1_replay.cpp)
target_link_libraries(edgeagent-c1-replay PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-c1-replay)

# E1 (runtime efficiency): one read-only tool call through agentd's registry and executor, for the
# MCP bridge that gives OpenCode the same tools (evaluation only, not installed).
add_executable(edgeagent-e1-tool eval/e1_tool.cpp)
target_link_libraries(edgeagent-e1-tool PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-e1-tool)

# E4 (coexistence): the primary video workload with frame-interval statistics (evaluation only,
# not installed). Needs GStreamer; skipped without it.
if(PkgConfig_FOUND)
    pkg_check_modules(EDGEAGENT_E4_GST QUIET IMPORTED_TARGET gstreamer-1.0)
endif()
if(EDGEAGENT_E4_GST_FOUND)
    add_executable(edgeagent-e4-workload e4/e4_workload.cpp)
    target_link_libraries(edgeagent-e4-workload PRIVATE PkgConfig::EDGEAGENT_E4_GST Threads::Threads)
    edgeagent_set_warnings(edgeagent-e4-workload)
    set_source_files_properties(e4/e4_workload.cpp PROPERTIES COMPILE_OPTIONS "-Wno-old-style-cast;-Wno-useless-cast")
else()
    message(STATUS "edgeagent-e4-workload: skipped (needs gstreamer-1.0)")
endif()
