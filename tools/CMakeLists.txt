# Read-only system tools. The static typed tool registry (tools/registry) is added in M2.

add_executable(edgeagent-snapshot system/snapshot_main.cpp)
target_link_libraries(edgeagent-snapshot PRIVATE edgeagent_core)
edgeagent_set_warnings(edgeagent-snapshot)

install(TARGETS edgeagent-snapshot RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime)
