# Dependency-free unit tests (offline build requirement). A test framework
# (e.g. GoogleTest via a Yocto/host package, not FetchContent) can be adopted later.
set(EDGEAGENT_FIXTURE_DIR "${PROJECT_SOURCE_DIR}/tests/fixtures")

function(edgeagent_unit_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE edgeagent_core)
    target_compile_definitions(${name} PRIVATE EDGEAGENT_FIXTURE_DIR="${EDGEAGENT_FIXTURE_DIR}")
    edgeagent_set_warnings(${name})
endfunction()

edgeagent_unit_test(test_version test_version.cpp)
add_test(NAME core.version COMMAND test_version)

edgeagent_unit_test(test_procfs test_procfs.cpp)
add_test(NAME resource.procfs COMMAND test_procfs)

edgeagent_unit_test(test_snapshot test_snapshot.cpp)
add_test(NAME resource.snapshot COMMAND test_snapshot)

# The CLI replay path must match the golden file too (same bytes as the library test).
add_test(NAME tools.snapshot.replay
         COMMAND ${CMAKE_COMMAND}
                 -DCMD=$<TARGET_FILE:edgeagent-snapshot>
                 -DFIXTURE=${EDGEAGENT_FIXTURE_DIR}/procfs/basic
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/replay_compare.cmake)
# Live sampling on the build host: must run and exit 0.
add_test(NAME tools.snapshot.live COMMAND edgeagent-snapshot --sample-ms 50 --top 3)
