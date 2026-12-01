# The privileged action broker (M4, T05; ADR-21). Its decision logic is a library so the
# unit tests exercise exactly what the helper runs.
add_library(edgeagent_actions src/helper_core.cpp)
target_include_directories(edgeagent_actions PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(edgeagent_actions PUBLIC edgeagent_core)
edgeagent_set_warnings(edgeagent_actions)

add_executable(edgeagent-helper helper_main.cpp)
target_link_libraries(edgeagent-helper PRIVATE edgeagent_actions)
edgeagent_set_warnings(edgeagent-helper)

install(TARGETS edgeagent-helper RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT runtime)
