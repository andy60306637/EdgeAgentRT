# Dependency-free unit tests (offline build requirement). A test framework
# (e.g. GoogleTest via a Yocto/host package, not FetchContent) can be adopted later.
add_executable(test_version test_version.cpp)
target_link_libraries(test_version PRIVATE edgeagent_core)
edgeagent_set_warnings(test_version)
add_test(NAME core.version COMMAND test_version)
