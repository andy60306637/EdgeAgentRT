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
